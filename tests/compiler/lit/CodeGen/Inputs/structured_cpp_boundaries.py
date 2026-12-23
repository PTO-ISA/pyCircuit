"""Exercise post-guard, result availability, reset and private verification."""

import argparse
import json
import os
import re
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

from structured_gfir_transactions import write_targets

INPUTS = Path(__file__).resolve().parent
PRIVATE = """

@ac.rule
def put0(value, data, enable):
    if enable:
        value = data


@ac.rule
def put1(value, data, enable):
    if enable:
        value = data


@ac.module
def Unused(p: ac.u1, q: ac.u1, data: ac.u8) -> ac.u8:  # noqa: N802
    value: ac.u8 = 0
    put0(value, data, p)
    put1(value, data, ~p)
    return value
"""


def first_error(result):
    line = next((s for s in result.stderr.splitlines() if "error:" in s), "")
    assert line and not result.stdout, result
    return line


def read_events(output, cycles):
    records = [json.loads(line) for line in output.splitlines() if line.strip()]
    result = records.pop()
    assert (result["kind"], result["status"], result["epoch_time"]) == (
        "result",
        "TERMINATED",
        str(cycles),
    ), result
    assert result["error"] is None, result
    return records


def check_events(records, late):
    if not late:
        assert not records, records
        return
    assert len(records) == 1, records
    event = records[0]
    assert (event["kind"], event["instance"], event["spec"]["event"]) == (
        "log",
        "root/writer",
        "increment",
    ), event
    assert json.loads(event["registration"])["rule"] == "step", event
    assert (event["evaluation_epoch"], event["commit_epoch"]) == ("0", "1"), event
    assert event["values"] == [{"kind": "integer", "value": "1"}], event


def with_idle_queue(text):
    # Keep the same Writer, Method bodies and log sites in both variants.
    primitive = (
        '  gfir.primitive @late.bench.Bench.__acir_native_aux native "fifo" version 1 '
        "{depth = 1 : i64, element = !ac.bits<8>, latency = 1 : i64, "
        'ready_policy = "local_occupancy"}\n'
    )
    instance = "    gfir.instance @aux of @late.bench.Bench.__acir_native_aux\n"
    for anchor, declaration in (
        ("  gfir.module @late.bench.Counter", primitive),
        ("    gfir.instance @counter", instance),
    ):
        assert text.count(anchor) == 1
        text = text.replace(anchor, declaration + anchor)
    return text


def build_case(args, run, out, name, cycles, *, idle_queue=False):
    d = out / (name + "-queue" if idle_queue else name)
    d.mkdir()
    source = d / "design.gfir.mlir"
    probe = d / "probe.cpp"
    for suffix, target in (("mlir", source), ("cpp", probe)):
        shutil.copyfile(INPUTS / f"structured-gfir-{name}.{suffix}", target)
    if idle_queue:
        source.write_text(with_idle_queue(source.read_text()))
    run(args.opt, source, "--gfir-verify", "-o", d / "reprinted.mlir")
    report = run(args.opt, source, "--gfir-print-transactions", "-o", os.devnull)
    (d / "transactions.txt").write_text(report.stderr)
    assert "transaction root." in report.stderr
    bundle = d / "behavioral.json"
    emitted = run(args.emitter, source, "--input-stage", "gfir", "--target", "cpp")
    bundle.write_text(emitted.stdout)
    generated = d / "generated"
    simulation = run(
        sys.executable,
        INPUTS / "structured_cpp_run.py",
        "--cxx",
        args.cxx,
        "--include",
        args.include,
        "--runtime",
        args.runtime,
        "--dir",
        generated,
        "--json",
        bundle,
        "--cycles",
        cycles,
    )
    (d / "events.jsonl").write_text(simulation.stdout)
    records = read_events(simulation.stdout, cycles)
    check_events(records, name == "late-guard")

    # The probe includes the generated adapter to see the exact model type.
    # The archive contributes the module implementations. Leave all generated
    # files and the original executable untouched.
    run(
        args.cxx,
        "-std=c++20",
        "-O2",
        "-Wall",
        "-Wextra",
        "-Wpedantic",
        "-Wshadow",
        "-Werror",
        "-isystem",
        args.include,
        "-I",
        generated,
        probe,
        generated / "build" / "libmodel.a",
        args.runtime,
        "-pthread",
        "-o",
        d / "probe",
    )
    checked = run(d / "probe")
    (d / "probe.txt").write_text(checked.stdout)
    if not idle_queue:
        print(checked.stdout, end="")
    return records, checked.stdout


# Use actual Python conditions. Their ac.control_site records exercise
# source attribution that the hand-written GFIR fixtures do not carry.
WRITERS = """import pycircuit as ac

@ac.system
def Bench():
    enable: ac.u1 = 0
    shared: ac.u8 = 0
    count_a: ac.u8 = 0
    count_b: ac.u8 = 0

    @ac.rule
    def rule_a() -> None:
        count_a = count_a + 1
        if enable:
            shared = 1
        enable = ~enable

    @ac.rule
    def rule_b() -> None:
        count_b = count_b + 1
        if ~enable:
            shared = 2

    @ac.rule
    def observe() -> None:
        ac.log("info", "state", count_a, count_b, shared)
"""


def check_conditionals(args, run, out):
    preamble, a, b, observer = WRITERS.split("    @ac.rule")
    for label, first, second in (("ab", a, b), ("ba", b, a)):
        d = out / ("conditional-" + label)
        d.mkdir()
        source = d / "bench.py"
        source.write_text("    @ac.rule".join((preamble, first, second, observer)))
        run(
            sys.executable,
            "-m",
            "pycircuit.cli",
            "compile",
            "-c",
            source,
            "--source-root",
            d,
            "--package-prefix",
            "writers",
            "-o",
            d / "bench",
        )
        target = d / "hierarchy"
        run(
            args.linker,
            "--body",
            d / "bench" / "bench.acir",
            "--header",
            d / "bench" / "bench.interface.acir",
            "--top",
            "writers.bench.Bench",
            "--preserve-hierarchy",
            "--output",
            target,
        )
        gfir = target / "design.gfir.mlir"
        text = gfir.read_text()
        assert len(re.findall(r"gfir\.if .*ac\.control_site", text)) == 2
        assert re.findall(r"gfir\.rule @rule_([ab])", text) == list(label)
        # Both writers reach shared, but only A can update enable.
        report = run(args.opt, gfir, "--gfir-print-transactions", "-o", os.devnull)
        assert write_targets(report.stderr) == [
            ("root.rule_a", "root.count_a"),
            ("root.rule_a", "root.enable"),
            ("root.rule_a", "root.shared"),
            ("root.rule_b", "root.count_b"),
            ("root.rule_b", "root.shared"),
        ], report.stderr
        emitted = run(args.emitter, gfir, "--input-stage", "gfir", "--target", "cpp")
        bundle = d / "behavioral.json"
        bundle.write_text(emitted.stdout)
        simulation = run(
            sys.executable,
            INPUTS / "structured_cpp_run.py",
            "--cxx",
            args.cxx,
            "--include",
            args.include,
            "--runtime",
            args.runtime,
            "--dir",
            d / "generated",
            "--json",
            bundle,
            "--cycles",
            5,
        )
        (d / "events.jsonl").write_text(simulation.stdout)
        records = read_events(simulation.stdout, 5)
        shared = [0, 2, 1, 2, 1]
        assert len(records) == len(shared), records
        for cycle, record in enumerate(records):
            assert record["kind"] == "log" and record["instance"] == "root", record
            assert record["spec"]["event"] == "state", record
            assert json.loads(record["registration"])["rule"] == "observe", record
            assert record["evaluation_epoch"] == str(cycle), record
            assert record["commit_epoch"] == str(cycle + 1), record
            assert record["values"] == [
                {"kind": "integer", "value": str(value)}
                for value in (cycle, cycle, shared[cycle])
            ], record
        print("CONDITIONAL", label, "both counters advance, shared=0,2,1,2,1")


def check_unselected(args, run, out):
    # Link the same units with and without the contested writers in the
    # selected design. Only the default hardware link proves unrelated writes.
    base = args.repo / "examples" / "sibling_atomic"
    accepted = None
    for label, suffix in (
        ("exclusive", PRIVATE),
        ("overlap", PRIVATE.replace("~p)", "q)")),
    ):
        d = out / ("private-" + label)
        d.mkdir()
        imports, arguments = [], []
        for unit in ("sibling_atomic", "bench"):
            source = d / (unit + ".py")
            source.write_text(
                (base / source.name).read_text() + (suffix if unit != "bench" else "")
            )
            run(
                sys.executable,
                "-m",
                "pycircuit.cli",
                "compile",
                "-c",
                source,
                "--source-root",
                d,
                "--package-prefix",
                "example_sibling_atomic",
                *imports,
                "-o",
                d / unit,
            )
            arguments.extend(
                (
                    "--body",
                    d / unit / (unit + ".acir"),
                    "--header",
                    d / unit / (unit + ".interface.acir"),
                )
            )
            imports.extend(("-I", d / unit))
        assert "Unused" in (d / "sibling_atomic" / "sibling_atomic.acir").read_text()
        for mode, flags in (("default", []), ("hierarchy", ["--preserve-hierarchy"])):
            target = d / mode
            rejected = mode == "default" and label == "overlap"
            result = run(
                args.linker,
                *arguments,
                "--top",
                "example_sibling_atomic.bench.SiblingAtomic",
                *flags,
                "--output",
                target,
                status=int(rejected),
            )
            if not rejected:
                run(args.linker, "--verify-only", "--design", target)
                text = (target / "design.gfir.mlir").read_text()
                definitions = re.findall(r"^\s*gfir\.module @([^\s(]+)", text, re.M)
                assert not any("Unused" in item for item in definitions), definitions
                assert len(definitions) == (5 if flags else 1), definitions
                assert (
                    "gfir.root @example_sibling_atomic.bench.SiblingAtomic " in text
                ), definitions
                if flags:
                    accepted = text
                print("PRIVATE", mode, label, "excluded")
            else:
                first = first_error(result)
                assert not target.exists() and re.search(
                    r"writ|collision", first, re.I
                ), first
                print("PRIVATE", mode, label, "rejected", first)

        selected = d / "selected"
        result = run(
            args.linker,
            *arguments,
            "--top",
            "example_sibling_atomic.sibling_atomic.Unused",
            "--preserve-hierarchy",
            "--output",
            selected,
            status=int(label == "overlap"),
        )
        if label == "overlap":
            assert not selected.exists()
            assert re.search(r"writ|conflict", first_error(result), re.I), result
            print("SELECTED overlap rejected")
        else:
            run(args.linker, "--verify-only", "--design", selected)
            print("SELECTED exclusive accepted")
    assert accepted
    return accepted


def check_rejections(args, run, out, atomic):
    conditional = (INPUTS / "structured-gfir-conditional-writers.mlir").read_text()
    assert conditional.count("gfir.if %disabled") == 1
    cases = {"overlap": conditional.replace("gfir.if %disabled", "gfir.if %enabled")}
    for name, symbol in (("missing", "absent"), ("wrong-type", "ledger")):
        cases[name], count = re.subn(
            r"^( *gfir\.instance @Reader of @.*?symbol = )@counter\}",
            r"\1@" + symbol + "}",
            atomic,
            flags=re.M,
        )
        assert count == 1, name
    for label, data in cases.items():
        # Verify an individual file, never a directory with a stale hash.
        source = out / (label + ".mlir")
        source.write_text(data)
        product = out / (label + ".verified.mlir")
        verified = run(args.opt, source, "--gfir-verify", "-o", product, status=1)
        emitted = run(
            args.emitter, source, "--input-stage", "gfir", "--target", "cpp", status=1
        )
        assert not product.exists(), product
        for result in (verified, emitted):
            first = first_error(result)
            if label == "overlap":
                assert all(
                    s in result.stderr for s in ("rule_a", "rule_b", "shared")
                ), result.stderr
                assert re.search(r"writ|conflict", first, re.I), first
            else:
                assert "reference actual" in first, first
        print("DIRECT", label, "verify=1 emit=1 no product")


def exercise(args, out):
    env = dict(
        os.environ,
        PYTHONPATH=str(args.repo / "python"),
        PYTHONDONTWRITEBYTECODE="1",
        PYCIRCUIT_SOURCE_COMPILER=args.source_compiler,
        PYCIRCUIT_LINKER=args.linker,
        PYCIRCUIT_EMITTER=args.emitter,
        PYCIRCUIT_OPT=args.opt,
    )

    def run(*command, status=0):
        argv = list(map(str, command))
        result = subprocess.run(
            argv, cwd=out, capture_output=True, text=True, env=env, timeout=300
        )
        record = {
            "command": argv,
            "cwd": str(out),
            "rc": result.returncode,
            "stdout": result.stdout,
            "stderr": result.stderr,
        }
        with (out / "commands.jsonl").open("a", encoding="utf-8") as log:
            print(json.dumps(record), file=log)
        assert result.returncode == status, record
        return result

    plain = build_case(args, run, out, "late-guard", 3)
    queued = build_case(args, run, out, "late-guard", 3, idle_queue=True)
    assert queued == plain, (plain, queued)
    print("PAIR two-result Method unchanged by an idle Queue")
    build_case(args, run, out, "zero-availability", 2)
    check_conditionals(args, run, out)
    atomic = check_unselected(args, run, out)
    check_rejections(args, run, out, atomic)


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--repo", type=Path, required=True)
    for tool in (
        "source-compiler",
        "linker",
        "opt",
        "emitter",
        "cxx",
        "include",
        "runtime",
    ):
        parser.add_argument("--" + tool, required=True)
    parser.add_argument("--out", type=Path)
    args = parser.parse_args()
    if not __debug__:
        parser.error("run this test without Python optimization")
    args.repo = args.repo.resolve()
    if args.out:
        args.out.mkdir(exist_ok=True)
        assert not any(args.out.iterdir()), args.out
        exercise(args, args.out.resolve())
    else:
        with tempfile.TemporaryDirectory(prefix="gfir-boundaries-") as directory:
            exercise(args, Path(directory).resolve())


if __name__ == "__main__":
    main()
