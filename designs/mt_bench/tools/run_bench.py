"""Measure an mt_bench build: worker sweep, byte-identical outputs, per-leaf Work.

    python3 tools/run_bench.py --build /tmp/mt_bench/hier --out /tmp/mt_bench/hier-results

Writes results.json and prints a markdown table. Runs the native simulator with
PYC_WORKERS=1/2/4/8 three times each, hashes every output, and measures each
leaf Work directly with the microbenchmark binary.
"""

from __future__ import annotations

import argparse
import hashlib
import json
import os
import statistics
import subprocess
import sys
from pathlib import Path


def run(command, env, timeout=1800):
    completed = subprocess.run(
        command, capture_output=True, text=True, env=env, timeout=timeout
    )
    if completed.returncode != 0:
        raise RuntimeError(
            f"command failed: {command}\n{completed.stdout}\n{completed.stderr}"
        )
    return completed


def sha256(path: Path) -> str:
    return hashlib.sha256(path.read_bytes()).hexdigest()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--build", type=Path, required=True)
    parser.add_argument("--out", type=Path, required=True)
    parser.add_argument("--cycles", type=int, default=700)
    parser.add_argument("--reps", type=int, default=3)
    parser.add_argument("--workers", default="1,2,4,8")
    args = parser.parse_args()

    args.out.mkdir(parents=True, exist_ok=True)
    env = dict(os.environ, PYC_SOURCE_CHECKS="0")
    receipt = json.loads((args.build / "build.json").read_text())
    binary = args.build / "build/mt_runner"
    micro = args.build / "build/mt_micro"
    has_micro = micro.exists()
    workers = [int(value) for value in args.workers.split(",")]

    rows, hashes = [], {}
    for count in workers:
        samples, last_hash = [], None
        for rep in range(args.reps):
            output = args.out / f"out-w{count}-r{rep}.bin"
            run_env = dict(env, PYC_WORKERS=str(count))
            completed = run([str(binary), str(args.cycles), str(output)], run_env)
            rows.append(
                {
                    "workers": count,
                    "rep": rep,
                    "cycles": args.cycles,
                    "seconds": json.loads(completed.stdout.strip())["seconds"],
                    "per_cycle_us": json.loads(completed.stdout.strip())[
                        "per_cycle_us"
                    ],
                }
            )
            digest = sha256(output)
            samples.append(json.loads(completed.stdout.strip())["seconds"])
            if last_hash is None:
                last_hash = digest
            elif last_hash != digest:
                raise RuntimeError(
                    f"worker count changed the output bytes at w={count}"
                )
        hashes[count] = last_hash
    baseline = statistics.median(
        r["seconds"] for r in rows if r["workers"] == workers[0]
    )
    table = []
    for count in workers:
        values = [r["seconds"] for r in rows if r["workers"] == count]
        median = statistics.median(values)
        table.append(
            {
                "workers": count,
                "median_s": median,
                "median_us_per_cycle": median / args.cycles * 1e6,
                "speedup": baseline / median,
            }
        )

    # Three microbenchmark passes; a leaf's Work cost is the least disturbed
    # sample (the CPU clock state moves the absolute level by a few percent).
    per_leaf, per_leaf_min = {}, {}
    micro_env = dict(env, PYC_WORKERS="1")
    for _ in range(3 if has_micro else 0):
        for line in run([str(micro)], micro_env).stdout.splitlines():
            if line.startswith("#") or not line or line.startswith("leaf,"):
                continue
            name, median, minimum = line.split(",")
            median, minimum = float(median), float(minimum)
            per_leaf[name] = min(per_leaf.get(name, 1e9), median)
            per_leaf_min[name] = min(per_leaf_min.get(name, 1e9), minimum)

    reference = args.out / "reference.bin"
    run(
        [
            sys.executable,
            str(Path(__file__).with_name("reference_model.py")),
            "--cycles",
            str(args.cycles),
            "--out",
            str(reference),
        ],
        env,
    )
    reference = {
        "sha256": sha256(reference),
        "matches": sha256(reference) == sorted(set(hashes.values()))[0],
    }

    results = {
        "variant": receipt.get("variant"),
        "flags": receipt.get("flags"),
        "optimization": receipt.get("optimization"),
        "build_seconds": round(
            sum(s.get("seconds", 0) for s in receipt.get("stages", [])), 1
        ),
        "stages": receipt.get("stages"),
        "tasks": receipt.get("tasks"),
        "task_total": receipt.get("pipeline_depth"),
        "cycles": args.cycles,
        "hashes": hashes,
        "identical": len(set(hashes.values())) == 1,
        "sha256": sorted(set(hashes.values()))[0],
        "table": table,
        "runs": rows,
        "per_leaf_us": per_leaf,
        "per_leaf_min_observed": per_leaf_min,
        "per_leaf_median_us": statistics.median(per_leaf.values()) if per_leaf else 0,
        "per_leaf_min_us": min(per_leaf.values()) if per_leaf else 0,
        "per_leaf_max_us": max(per_leaf.values()) if per_leaf else 0,
        "reference": reference,
    }
    (args.out / "results.json").write_text(json.dumps(results, indent=2) + "\n")

    print("variant", results["variant"], "flags", results["flags"])
    print("build_seconds", results["build_seconds"])
    print("tasks", json.dumps(results["tasks"]))
    print("sha256", results["sha256"], "identical", results["identical"])
    print("| workers | median s | us/cycle | speedup |")
    print("|---|---|---|---|")
    for row in table:
        print(
            f"| {row['workers']} | {row['median_s']:.4f} | "
            f"{row['median_us_per_cycle']:.2f} | {row['speedup']:.2f}x |"
        )
    median_us = results["per_leaf_median_us"]
    min_us = results["per_leaf_min_us"]
    max_us = results["per_leaf_max_us"]
    if per_leaf:
        print(
            f"per-leaf Work us: median {median_us:.2f} min {min_us:.2f} max {max_us:.2f}"
        )
    else:
        print("per-leaf Work us: not measured (behavioral build)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
