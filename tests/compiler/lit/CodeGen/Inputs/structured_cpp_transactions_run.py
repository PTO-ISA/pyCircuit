"""Emit and build the preserved hierarchy packages from the transaction test."""

import argparse
import json
import subprocess
import sys
import tempfile
from pathlib import Path

import structured_cpp_transactions as events
import structured_gfir_transactions as packages

INPUTS = Path(__file__).resolve().parent


def run(directory, command, stdout, stderr, status=0):
    argv = list(map(str, command))
    result = subprocess.run(
        argv, cwd=directory, capture_output=True, text=True, timeout=300
    )
    (directory / stdout).write_text(result.stdout)
    (directory / stderr).write_text(result.stderr)
    with (directory / "commands.jsonl").open("a", encoding="utf-8") as log:
        print(
            json.dumps(
                {
                    "command": argv,
                    "cwd": str(directory),
                    "rc": result.returncode,
                    "stdout": stdout,
                    "stderr": stderr,
                }
            ),
            file=log,
        )
    if result.returncode != status:
        raise SystemExit(
            f"{argv} returned {result.returncode}, expected {status}\n"
            f"{result.stderr}\n{result.stdout[:2048]}"
        )
    return result


def check_split(name, bundle):
    top, definitions = packages.EXAMPLES[name]
    assert bundle["layout"] == "split-files"
    assert bundle["root_cpp_name"] == f"::example_{name}::bench::{top}"
    files = [f for group in bundle["source_groups"] for f in group["files"]]
    headers = [f["definitions"] for f in files if f["kind"] == "header"]
    sources = [f for f in files if f["kind"] == "source"]
    assert len(sources) == definitions == len(headers), name
    assert sorted(headers) == sorted(f["definitions"] for f in sources)
    assert len({f["definitions"][0] for f in sources}) == definitions
    for f in sources:
        short = f["definitions"][0].rsplit(".", 1)[1]
        assert short + "::" in f["text"], f["path"]


def exercise(args, out):
    packages.exercise(args, out)
    for name in events.SITES:
        d = out / name
        command = [
            args.emitter,
            d / "hierarchy" / packages.IR,
            "--input-stage",
            "gfir",
            "--target",
            "cpp",
        ]
        result = run(d, command, "behavioral.json", "emit.log")
        check_split(name, json.loads(result.stdout))
        root = d / "generated"
        include = args.repo.resolve() / "include"
        run(
            d,
            [
                sys.executable,
                INPUTS / "structured_cpp_run.py",
                "--cxx",
                args.cxx,
                "--include",
                include,
                "--runtime",
                args.runtime,
                "--dir",
                root,
                "--json",
                d / "behavioral.json",
                "--cycles",
                "4",
            ],
            "events.jsonl",
            "build-run.log",
        )
        build = root / "build"
        # The fourth pair in 'atomic committed' is still the pre-Xfer value.
        # A fresh five-cycle run of the very same executable reads the fourth
        # commit, including the first increment of shared (10 -> 11).
        run(
            d,
            [build / "pycircuit_sim", "--cycles", "5", "--events", "-"],
            "readback.jsonl",
            "readback.log",
        )
        with (d / "check.txt").open("w", encoding="utf-8") as report:
            for cycles, log in ((4, "events.jsonl"), (5, "readback.jsonl")):
                summary = events.check(name, cycles, d / log)
                print(summary, file=report)
                print(summary)

        # Probe the same compiled model, with no instrumentation in production.
        flag = ["-DTEST_ALIASES"] if name == "sibling_aliases" else []
        run(
            d,
            [
                args.cxx,
                "-std=c++20",
                "-O2",
                "-Wall",
                "-Wextra",
                "-Werror",
                "-isystem",
                include,
                "-I",
                root,
                *flag,
                INPUTS / "structured-cpp-transactions.cpp",
                build / "libmodel.a",
                args.runtime,
                "-pthread",
                "-o",
                build / "probe",
            ],
            "probe-build.out",
            "probe-build.log",
        )
        probe = run(d, [build / "probe"], "probe.txt", "probe.log")
        assert len(probe.stdout.splitlines()) == 8, probe
        print(f"PROBE {name} fire, candidates and reset")


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--repo", required=True, type=Path)
    for option in ("source-compiler", "linker", "opt", "emitter", "cxx", "runtime"):
        parser.add_argument("--" + option, required=True)
    parser.add_argument("--out", type=Path)
    parser.set_defaults(baseline=None)
    args = parser.parse_args()
    if not __debug__:
        parser.error("run this test without Python optimization")
    if args.out:
        args.out.mkdir(exist_ok=True)
        assert not any(args.out.iterdir()), args.out
        exercise(args, args.out.resolve())
    else:
        with tempfile.TemporaryDirectory(prefix="cpp-transactions-") as directory:
            exercise(args, Path(directory).resolve())


if __name__ == "__main__":
    main()
