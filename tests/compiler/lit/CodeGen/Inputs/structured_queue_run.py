"""Check the transaction Pipeline against independent hardware-cycle schedules."""

import argparse
import json
import os
import sys
import tempfile
from pathlib import Path

from structured_cpp_transactions_run import INPUTS, check_split, run

NAME = "queue_rule_pipeline"
# Entry admissions, successful transfers and output pops in each run. Each
# queue holds one packet. The consumer is disabled before cycle 6. Local space
# cannot reuse a full slot this edge, and latency 3 delays each replacement.
SCHEDULE = {
    "pipeline": ((0, 1, 6, 7), (1, 6, 7, 8), (6, 7, 8, 9)),
    "local": ((0, 2, 8), (1, 7, 9), (6, 8)),
    "delayed": ((0, 3, 6, 9), (3, 6, 9), (6, 9)),
}
SITES = {
    "queue committed": ("root", "inspect", "bench.py", 36),
    "queue received": ("root", "consume", "bench.py", 31),
    "queue progress": ("root/pipeline", "progress", "queue_rule_pipeline.py", 58),
}


def expected(case, cycles):
    pushes, transfers, pops = SCHEDULE[case]
    # The accumulator adds each input (10 + tag) plus two.
    sums = [0, 12, 25, 39, 54]
    sent = moved = received = 0
    for c in range(cycles):
        tick = c % 16
        if c in pops:
            yield c, "queue received", [tick, received, sums[received + 1]]
        yield c, "queue committed", [tick, sent, received, sums[moved], moved]
        yield c, "queue progress", [moved]
        sent += c in pushes
        moved += c in transfers
        received += c in pops


def records(path):
    rows = [json.loads(line) for line in path.read_text().splitlines()]
    tail = rows.pop()
    assert tail["kind"] == "result" and tail["reset_semantics"] == "strict", tail
    return rows, tail


def check(path, case, requested, baseline):
    failed = requested == 22
    cycles = 21 if failed else requested
    rows, result = records(path)
    wanted = list(expected(case, cycles))
    assert len(rows) == len(wanted), (path, len(rows), len(wanted))
    sites = {}
    for row, (epoch, event, values) in zip(rows, wanted, strict=True):
        where = path, epoch, event, row
        instance, rule, source, line = SITES[event]
        assert row["kind"] == "log" and row["instance"] == instance, where
        assert row["spec"]["event"] == event, where
        assert row["evaluation_epoch"] == str(epoch), where
        assert row["commit_epoch"] == str(epoch + 1), where
        assert row["values"] == [
            {"kind": "integer", "value": str(value)} for value in values
        ], where
        site = json.loads(row["site"])
        assert json.loads(row["registration"])["rule"] == rule, where
        assert site["source"]["path"] == source and site["span"][0] == line, where
        sites[event] = {"instance": instance, "rule": rule, "site": site}
    assert result["status"] == ("FAILED" if failed else "TERMINATED"), result
    assert result["epoch_time"] == str(cycles), result
    error = result["error"]
    if failed:
        assert error["code"] == "source_check_failed", error
        assert error["phase"] == "check" and error["instance"] == "root", error
        assert (
            error["message"] == "queue pipeline: producer held by backpressure"
        ), error
        assert (
            error["source"]["path"] == "bench.py" and error["source"]["line"] == 38
        ), error
    else:
        assert error is None, result

    if baseline and case == "pipeline":
        # The old expanded model logged the child at root in both phases.
        old = baseline / (NAME + ("_c22" if failed else "")) / "events.jsonl"
        archived, tail = records(old)
        assert len(archived) == 2 * len(rows), old
        assert (
            tail["epoch_time"] == str(2 * cycles) and tail["status"] == result["status"]
        ), tail
        for phase in (0, 1):
            half = [x for x in archived if int(x["evaluation_epoch"]) % 2 == phase]
            assert len(half) == len(rows), old
            for prev, row in zip(half, rows, strict=True):
                assert prev["instance"] == "root", prev
                assert int(prev["evaluation_epoch"]) // 2 == int(
                    row["evaluation_epoch"]
                ), prev
                assert (
                    prev["spec"] == row["spec"] and prev["values"] == row["values"]
                ), (prev, row)
                sites[row["spec"]["event"]]["legacy"] = {
                    "instance": prev["instance"],
                    "site": json.loads(prev["site"]),
                }
        path.with_suffix(".sites.json").write_text(json.dumps(sites, indent=2) + "\n")
        print(f"BASELINE {old} both phases match")

    print(
        f"{case} request={requested} committed={cycles} events={len(rows)} status={result['status']}"
    )


def link(args, out):
    base = args.repo.resolve() / "examples" / NAME
    package = "example_" + NAME
    os.environ.update(
        PYTHONPATH=str(args.repo.resolve() / "python"),
        PYTHONDONTWRITEBYTECODE="1",
        PYCIRCUIT_SOURCE_COMPILER=args.source_compiler,
        PYCIRCUIT_LINKER=args.linker,
        PYCIRCUIT_OPT=args.opt,
    )
    imports, units = [], []
    for unit in (NAME, "bench"):
        target = out / unit
        run(
            out,
            [
                sys.executable,
                "-m",
                "pycircuit.cli",
                "compile",
                "-c",
                base / (unit + ".py"),
                "--source-root",
                base,
                "--package-prefix",
                package,
                *imports,
                "-o",
                target,
            ],
            unit + ".txt",
            unit + ".err",
        )
        imports += ["-I", target]
        units += [
            "--body",
            target / (unit + ".acir"),
            "--header",
            target / (unit + ".interface.acir"),
        ]
    dest = out / "hierarchy"
    run(
        out,
        [
            args.linker,
            *units,
            "--top",
            package + ".bench.QueueRulePipelineSystem",
            "--preserve-hierarchy",
            "--output",
            dest,
        ],
        "link.txt",
        "link.err",
    )
    run(
        out,
        [args.linker, "--verify-only", "--design", dest],
        "verify.txt",
        "verify.err",
    )
    return dest / "design.gfir.mlir"


def exercise(args, out):
    original = link(args, out)
    text = original.read_text()
    assert "gfir.hierarchy = 1 : i64" in text
    policy = 'ready_policy = "downstream_pop"'
    latency = "latency = 1 : i64"
    assert text.count(policy) == text.count(latency) == 2
    # Both variants end before the original cycle-10 throughput assertions.
    for name, ir, cycles in (
        ("pipeline", text, 12),
        ("local", text.replace(policy, 'ready_policy = "local_occupancy"'), 10),
        ("delayed", text.replace(latency, "latency = 3 : i64"), 10),
    ):
        work = out / name
        work.mkdir()
        source = original
        if name != "pipeline":
            source = work / original.name
            source.write_text(ir)
        run(
            work,
            [args.opt, source, "--gfir-verify", "-o", os.devnull],
            "verify.txt",
            "verify.err",
        )
        result = run(
            work,
            [args.emitter, source, "--input-stage", "gfir", "--target", "cpp"],
            "behavioral.json",
            "emit.log",
        )
        check_split(NAME, json.loads(result.stdout))
        generated = work / "generated"
        run(
            work,
            [
                sys.executable,
                INPUTS / "structured_cpp_run.py",
                "--cxx",
                args.cxx,
                "--include",
                args.repo.resolve() / "include",
                "--runtime",
                args.runtime,
                "--dir",
                generated,
                "--json",
                work / "behavioral.json",
                "--cycles",
                cycles,
            ],
            "events.jsonl",
            "build-run.log",
        )
        check(work / "events.jsonl", name, cycles, args.baseline)
        if name == "pipeline":
            # On counter wrap the c5 assertion fails. No observation or state
            # from the rejected c21 edge may escape.
            run(
                work,
                [generated / "build/pycircuit_sim", "--cycles", 22, "--events", "-"],
                "failed.jsonl",
                "failed.log",
                status=1,
            )
            check(work / "failed.jsonl", name, 22, args.baseline)
            probe = generated / "build/queue-probe"
            run(
                work,
                [
                    args.cxx,
                    "-std=c++20",
                    "-O2",
                    "-Wall",
                    "-Wextra",
                    "-Werror",
                    "-isystem",
                    args.repo.resolve() / "include",
                    "-I",
                    generated,
                    INPUTS / "structured-queue-probe.cpp",
                    generated / "build/libmodel.a",
                    args.runtime,
                    "-pthread",
                    "-o",
                    probe,
                ],
                "probe-build.txt",
                "probe-build.log",
            )
            run(work, [probe], "probe.txt", "probe.err")
            print("PROBE admissions, old heads, c6 discard and retry, reset")


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--repo", type=Path, required=True)
    for flag in ("source-compiler", "linker", "opt", "emitter", "cxx", "runtime"):
        parser.add_argument("--" + flag, required=True)
    parser.add_argument("--out", type=Path)
    parser.add_argument(
        "--baseline", type=Path, help="optional historical two-phase event directory"
    )
    args = parser.parse_args()
    if not __debug__:
        parser.error("run without Python optimization")
    if args.out:
        args.out.mkdir(exist_ok=True)
        assert not any(args.out.iterdir()), args.out
        exercise(args, args.out.resolve())
    else:
        with tempfile.TemporaryDirectory(prefix="cpp-queue-") as temp:
            exercise(args, Path(temp).resolve())


if __name__ == "__main__":
    main()
