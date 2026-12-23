"""Measure the two-round FFN AllGather workload on WSE-Lite."""

import csv
import json
import statistics
import sys
import subprocess
from pathlib import Path

root = Path(__file__).resolve().parents[1]
rows = []
for trial in range(8):
    run = subprocess.run(
        [sys.executable, "driver/pypto.py", "workloads/ffn_allgather"],
        check=True,
        capture_output=True,
        text=True,
        cwd=root,
    )
    (root / "build/logs" / f"benchmark-{trial}.log").write_text(run.stdout)
    line = next(
        line for line in run.stdout.splitlines() if line.startswith("benchmark,")
    )
    fields = line.split(",")
    values = dict(zip(fields[1::2], fields[2::2], strict=True))
    rows.append(
        {
            "trial": trial,
            "warmup": trial == 0,
            "cycles": int(values["cycles"]),
            "seconds": float(values["wall_seconds"]),
            "cycles_per_second": float(values["cycles_per_second"]),
        }
    )
with (root / "build/logs/benchmark.csv").open("w") as stream:
    writer = csv.DictWriter(stream, fieldnames=list(rows[0]))
    writer.writeheader()
    writer.writerows(rows)
summary = {
    "samples": 7,
    "warmup_samples_excluded": 1,
    "cycles_per_sample": rows[1]["cycles"],
    "median_cycles_per_second": statistics.median(
        row["cycles_per_second"] for row in rows[1:]
    ),
    "method": "one worker; build.sh -O3; four-state low/high sampling; "
    "includes Calendar installation, two FFN rounds with per-cycle traffic and access checks; "
    "excludes compilation, Build/reset, task/schedule preparation and process startup",
}
(root / "build/logs/benchmark.json").write_text(json.dumps(summary, indent=2) + "\n")
print(json.dumps(summary, indent=2))
