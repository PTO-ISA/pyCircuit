"""Check writable formals, branch-local state versions and captured controls."""

import argparse
import hashlib
import json
import os
import re
import subprocess
import sys
import tempfile
from pathlib import Path
from textwrap import indent

from structured_gfir_transactions import write_targets

INPUTS = Path(__file__).resolve().parent


def conflict(result, state, prefix="root"):
    expected = f"conflicting writes to {state} by {prefix}.a and {prefix}.b"
    assert expected in result.stderr and not result.stdout, result


def controls(report, kind, source):
    """Associate a predicate with its transaction, without fixing atom numbers."""
    found = {}
    for line in report.splitlines():
        if line.startswith("transaction "):
            rule = line.split()[1]
        if line.startswith(f"  {kind} ") and f"source={source}" in line.split():
            assert rule not in found, line
            found[rule] = re.search(r"\brequires=(!?v\d+)\b", line)[1]
    return found


def check_formals(args, run, out):
    original = (INPUTS / "structured-gfir-writable-guard.mlir").read_text()
    # Move out past gate without changing the order of the two SSA inputs.
    shifted = (
        original.replace(
            "%out: !ac.bits<8>, %gate: !ac.bits<1>",
            "%gate: !ac.bits<1>, %out: !ac.bits<8>",
        )
        .replace("!ac.bits<8>, !ac.bits<1>", "!ac.bits<1>, !ac.bits<8>")
        .replace("out = 0 :", "out = 1 :")
        .replace("bindings(0 =", "bindings(1 =")
    )
    assert shifted.count("bindings(1 =") == 2
    for pos, template in enumerate((original, shifted)):
        for label, operands, status in (
            ("different", "%e, %ne", 1),
            ("equal", "%e, %e", 1),
            ("exclusive", "%ne, %e", 0),
        ):
            d = out / f"formal-{pos}-{label}"
            package = d / "design"
            package.mkdir(parents=True)
            ir = package / "design.gfir.mlir"
            assert template.count("(%e, %ne)") == 1
            ir.write_text(template.replace("(%e, %ne)", f"({operands})"))
            manifest = {
                "kind": "pycircuit-gfir",
                "root": "@writers.bench.Bench",
                "design": {
                    "path": ir.name,
                    "sha256": hashlib.sha256(ir.read_bytes()).hexdigest(),
                },
                "sources": [{"source": {"package": "writers", "path": "bench.py"}}],
            }
            (package / "gfir.json").write_text(json.dumps(manifest) + "\n")
            checked = run(
                args.linker, "--verify-only", "--design", package, status=status
            )
            opt = verify(args, run, ir, d, status)
            if status:
                for result in (checked, opt):
                    conflict(result, "root.owner.shared")
            else:
                gates = controls(opt.stderr, "guard", "root.enable")
                assert gates["root.a"] == "!" + gates["root.b"], gates
                for rule in "ab":
                    assert f"  write root.count_{rule} " in opt.stderr
            print(f"FORMAL position={pos} {label} opt={status} directory={status}")


COUNTER = """import pycircuit as ac

@ac.module
def Counter():
    count: ac.u8 = 0

    @ac.method
    def inc() -> None:
        count = count + 1

    @ac.method
    def read() -> ac.u8:
        return count
"""

LOCAL = """import pycircuit as ac

@ac.system
def Bench():
    mode: ac.u1 = 0
    en: ac.u1 = 0
    shared: ac.u8 = 0

    @ac.rule
    def a() -> None:
{body}

    @ac.rule
    def b() -> None:
        if ~en:
            shared = 2

    @ac.rule
    def tick() -> None:
        mode = ~mode
        ac.log("info", "state", shared)
"""

BORROWED = (
    COUNTER
    + """
@ac.module
def Enabler():
    en: ac.u1 = 0

    @ac.method
    def toggle() -> None:
        en = ~en

    @ac.method
    def value() -> ac.u1:
        return en

@ac.module
def Stepper(c: Counter, e: Enabler, mode: ac.u1):
    @ac.rule
    def a() -> None:
{body}

    @ac.rule
    def b() -> None:
        other = e.value()
        if ~other:
            c.inc()

@ac.system
def Bench():
    mode: ac.u1 = 0
    en = Enabler()
    c = Counter()
    Stepper(c, en, mode)

    @ac.rule
    def tick() -> None:
        mode = ~mode
        ac.log("info", "state", c.read())
"""
)

CAPTURE = (
    COUNTER
    + """
@ac.module
def Stepper(c: Counter, enable: ac.u1):
    @ac.rule
    def step() -> None:
        if enable:
            c.inc()

@ac.system
def Bench():
    en: ac.u1 = 0
    alt: ac.u1 = 1
    c = Counter()
    Stepper(c, {signal})

    @ac.rule
    def tick() -> None:
        ac.log("info", "state", c.read())
"""
)


# No local Rule consumes these graph values. A call must schedule them on
# its actual receiver, including when it reaches that receiver via Relay.
METHOD_CAPTURE = """import pycircuit as ac

@ac.module
def Meter(blocked: ac.u1):
    count: ac.u8 = 0
    ready = ~blocked
    before = count + 1
    unused = count + 7

    @ac.method(guard=lambda amount: ready)
    def add(amount: ac.u8) -> ac.u8:
        count = count + amount
        return before + count

    @ac.method
    def debug() -> ac.u8:
        return unused

@ac.module
def Relay(target: Meter):
    @ac.method
    def send(amount: ac.u8) -> ac.u8:
        return target.add(amount)

@ac.system
def Bench():
    phase: ac.u1 = 0
    a: ac.u8 = 0
    b: ac.u8 = 0
    left = Meter(phase)
    right = Meter(~phase)
    relay = Relay(left)

    @ac.rule
    def first() -> None:
        a = relay.send(2)

    @ac.rule
    def second() -> None:
        b = right.add(3)

    @ac.rule
    def tick() -> None:
        phase = ~phase
        ac.log("info", "state", a + b)
"""


# The first external writer targets x on the left and y on the right.
# Only the left has a second writer. Both instances must share one Xfer.
SHARED_DEFINITION = """import pycircuit as ac

@ac.module
def Pair():
    x: ac.u8 = 0
    y: ac.u8 = 0

    @ac.method
    def advance_x() -> None:
        x = x + 1

    @ac.method
    def advance_y() -> None:
        y = y + 2

    @ac.method
    def total() -> ac.u8:
        return x + y

@ac.system
def Bench():
    left = Pair()
    right = Pair()

    @ac.rule
    def first() -> None:
        left.advance_x()

    @ac.rule
    def second() -> None:
        right.advance_y()

    @ac.rule
    def third() -> None:
        left.advance_y()

    @ac.rule
    def tick() -> None:
        ac.log("info", "state", left.total() + right.total())
"""


def verify(args, run, ir, d, status=0):
    result = run(
        args.opt,
        ir,
        "--gfir-verify",
        "--gfir-print-transactions",
        "-o",
        os.devnull,
        status=status,
    )
    (d / ("verify.err" if status else "transactions.txt")).write_text(result.stderr)
    return result


def link(args, run, d, source, overlap=None):
    d.mkdir()
    bench = d / "bench.py"
    bench.write_text(source)
    unit, package = d / "unit", d / "design"
    run(
        sys.executable,
        "-m",
        "pycircuit.cli",
        "compile",
        "-c",
        bench,
        "--source-root",
        d,
        "--package-prefix",
        "demo",
        "-o",
        unit,
    )
    result = run(
        args.linker,
        "--body",
        unit / "bench.acir",
        "--header",
        unit / "bench.interface.acir",
        "--top",
        "demo.bench.Bench",
        "--preserve-hierarchy",
        "--output",
        package,
        status=int(bool(overlap)),
    )
    if overlap:
        conflict(result, *overlap)
        assert not package.exists(), package
        print(f"REJECT {d.name} state={overlap[0]}")
        return None
    run(args.linker, "--verify-only", "--design", package)
    ir = package / "design.gfir.mlir"
    return verify(args, run, ir, d).stderr


def simulate(args, run, d, expected):
    ir = d / "design" / "design.gfir.mlir"
    bundle = d / "behavioral.json"
    emitted = run(args.emitter, ir, "--input-stage", "gfir", "--target", "cpp")
    bundle.write_text(emitted.stdout)
    result = run(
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
    (d / "events.jsonl").write_text(result.stdout)
    *events, end = [json.loads(line) for line in result.stdout.splitlines() if line]
    assert (end["kind"], end["status"], end["epoch_time"], end["error"]) == (
        "result",
        "TERMINATED",
        "5",
        None,
    ), end
    assert len(events) == len(expected) == 5, events
    for cycle, event in enumerate(events):
        assert event["kind"] == "log" and event["instance"] == "root", event
        assert json.loads(event["registration"])["rule"] == "tick", event
        assert event["spec"]["event"] == "state", event
        assert event["evaluation_epoch"] == str(cycle), event
        assert event["commit_epoch"] == str(cycle + 1), event
        assert event["values"] == [
            {"kind": "integer", "value": str(expected[cycle])}
        ], event
    print(f"SIM {d.name} values={','.join(map(str, expected))}")


def check_branches(args, run, out):
    for route, template, toggle, read, en, state, prefix, expected in (
        (
            "local",
            LOCAL,
            "en = ~en",
            "if en:\n    shared = 1",
            "root.en",
            "root.shared",
            "root",
            [0, 2, 2, 1, 1],
        ),
        (
            "borrowed",
            BORROWED,
            "e.toggle()",
            "value = e.value()\nif value:\n    c.inc()",
            "root.en.en",
            "root.c.count",
            "root.Stepper",
            [0, 1, 2, 3, 3],
        ),
    ):
        for arm, condition, yes, no in (
            ("first", "mode", toggle, read),
            ("last", "~mode", read, toggle),
        ):
            body = (
                f"if {condition}:\n{indent(yes, '    ')}\nelse:\n{indent(no, '    ')}"
            )
            source = template.format(body=indent(body, "        "))
            d = out / f"{route}-{arm}"
            report = link(args, run, d, source)
            gates = controls(report, "if", en)
            assert gates[prefix + ".b"] == "!" + gates[prefix + ".a"], gates
            # All reads of en here must see the cycle-start value. A write
            # in the other arm must not be listed as a possible candidate.
            for line in report.splitlines():
                if line.startswith(f"  read {en} "):
                    assert "candidate=" not in line, line
            simulate(args, run, d, expected)
        # Give the second writer the same grant as the first.
        overlap = source.replace("if ~en:", "if en:").replace("if ~other:", "if other:")
        assert overlap != source
        link(args, run, out / f"{route}-overlap", overlap, (state, prefix))

    # The test of en now follows a real write, either unconditional or
    # on the mode arm of a completed branch. Both writers can fire.
    for label, update in (
        ("after-write", "en = ~en"),
        ("after-join", "if mode:\n    en = ~en"),
    ):
        body = indent(update + "\nif en:\n    shared = 1", "        ")
        link(args, run, out / label, LOCAL.format(body=body), ("root.shared",))

    # After a nested join a read can see either the initial value or the
    # write. A new unconditional write restores a unique reaching step.
    body = "if mode:\n    if en:\n        en = ~en\nen = ~en\nen = ~en"
    source = LOCAL.format(body=indent(body, "        "))
    report = link(args, run, out / "nested-join", source)
    steps = report.split("transaction root.a ", 1)[1].split("transaction ", 1)[0]
    writes = re.findall(r"^  write root\.en step=(\d+) ", steps, re.M)
    reads = re.findall(r"^  read root\.en .* candidate=(\w+)", steps, re.M)
    assert len(writes) == 3 and reads == ["merged", writes[1]], steps


def check_captures(args, run, out):
    d = out / "method-capture"
    link(args, run, d, METHOD_CAPTURE)
    # The guard alternates receivers. Each add returns (old + 1) + new.
    # Left publishes 3, 7 and right publishes 4, 10 on alternate ticks.
    simulate(args, run, d, [0, 3, 7, 11, 17])

    for label, signal, values in (("off", "en", [0] * 5), ("on", "alt", range(5))):
        d = out / label
        report = link(args, run, d, CAPTURE.format(signal=signal))
        predicate = controls(report, "if", "root." + signal)["root.Stepper.step"]
        assert not predicate.startswith("!"), predicate
        path = re.search(r"^  call root\.c\.inc .*?\bpath=(\d+)\b", report, re.M)
        assert (
            path and f"condition {path[1]} parent=0 {predicate}" in report.splitlines()
        ), report
        print(f"CAPTURE {label} source=root.{signal}")
        simulate(args, run, d, values)


def exercise(args, out):
    out = out.resolve()
    env = dict(
        os.environ,
        PYTHONPATH=str(args.repo.resolve() / "python"),
        PYTHONDONTWRITEBYTECODE="1",
        PYCIRCUIT_SOURCE_COMPILER=args.source_compiler,
        PYCIRCUIT_LINKER=args.linker,
        PYCIRCUIT_OPT=args.opt,
        PYCIRCUIT_EMITTER=args.emitter,
    )

    def run(*command, status=0):
        argv = list(map(str, command))
        result = subprocess.run(
            argv, cwd=out, env=env, capture_output=True, text=True, timeout=300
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

    check_formals(args, run, out)
    check_branches(args, run, out)
    check_captures(args, run, out)
    pair = out / "shared-definition"
    report = link(args, run, pair, SHARED_DEFINITION)
    assert write_targets(report) == [
        ("root.first", "root.left.x"),
        ("root.second", "root.right.y"),
        ("root.third", "root.left.y"),
    ], report
    simulate(args, run, pair, [0, 5, 10, 15, 20])
    sources = list((pair / "generated").rglob("Pair.cpp"))
    assert len(sources) == 1, sources
    print("BINDINGS PASS")


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--repo", required=True, type=Path)
    for name in (
        "source-compiler",
        "linker",
        "opt",
        "emitter",
        "cxx",
        "include",
        "runtime",
    ):
        parser.add_argument("--" + name, required=True)
    parser.add_argument("--out", type=Path)
    args = parser.parse_args()
    if not __debug__:
        parser.error("run this test without Python optimization")
    if args.out:
        args.out.mkdir(exist_ok=True)
        assert not any(args.out.iterdir()), args.out
        exercise(args, args.out)
    else:
        with tempfile.TemporaryDirectory(prefix="gfir-bindings-") as directory:
            exercise(args, Path(directory))


if __name__ == "__main__":
    main()
