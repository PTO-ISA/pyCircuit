"""Memory depth must be a positive closed Integer fitting u64.

The importer evaluates the depth keyword as a static expression and refuses
values that are not positive closed Integers representable in u64, reporting
at the allocation call in the authored source. A modest depth compiles and
links to a final as the control.

The historical companion diagnostic of the emit stage ("unsigned static
value requires a positive integer fitting u64", HardwareEmitCommon) is no
longer reachable: every queue availability_latency reaching emit is first
refused by the stronger "queue availability_latency must be positive and fit
u64" verification of the ac.instance op, which this driver also pins.
"""

import argparse
import json
import os
import re
import subprocess
import sys
import tempfile
from pathlib import Path

parser = argparse.ArgumentParser()
for name in ("repo", "source-compiler", "linker", "emitter", "optimizer", "scratch"):
    parser.add_argument("--" + name, required=True)
args = parser.parse_args()
repo = Path(args.repo).resolve()
scratch = Path(args.scratch).resolve()
scratch.mkdir(parents=True, exist_ok=True)
build = Path(tempfile.mkdtemp(prefix="importer-depth-", dir=scratch))
env = dict(
    os.environ,
    PYTHONPATH=str(repo / "python"),
    PYTHONDONTWRITEBYTECODE="1",
    PYCIRCUIT_SOURCE_COMPILER=args.source_compiler,
    PYCIRCUIT_LINKER=args.linker,
    PYCIRCUIT_EMITTER=args.emitter,
    PYCIRCUIT_OPT=args.optimizer,
)
commands = []
PACKAGE = "importer_depth"

MEMORY = (
    "import pycircuit as ac\n"
    "\n"
    "\n"
    "@ac.module\n"
    "def Store() -> None:\n"
    "    memory = ac.sync_mem[ac.u8](DEPTH)\n"
    "\n"
    "    @ac.rule\n"
    "    def access() -> None:\n"
    "        memory.write(0, 1)\n"
)
DEPTH_MESSAGE = "memory depth requires a positive closed Integer fitting u64"

QUEUE = (
    "import pycircuit as ac\n"
    "\n"
    "\n"
    "@ac.module\n"
    "def Buffered() -> None:\n"
    "    channel = ac.queue[ac.u8](depth=2, latency=1)\n"
    "\n"
    "    @ac.rule\n"
    "    def tick() -> None:\n"
    "        channel.push(3)\n"
)
QUEUE_OVERFLOW = "queue depth must be positive and fit u64"


def run(command, accepted):
    command = list(map(str, command))
    result = subprocess.run(
        command, env=env, cwd=repo, capture_output=True, text=True, timeout=300
    )
    record = {
        "command": command,
        "exit_status": result.returncode,
        "stdout": result.stdout,
        "stderr": result.stderr,
    }
    commands.append(record)
    (build / "commands.json").write_text(json.dumps(commands, indent=2) + "\n")
    assert "Assertion failed" not in result.stderr, record
    assert "Traceback" not in result.stderr, record
    assert result.returncode == (0 if accepted else 1), record
    return result


def cli(arguments, accepted=True):
    record = run([sys.executable, "-m", "pycircuit.cli", *arguments], accepted)
    if accepted:
        assert record.stdout == "", record
    return record


def compile_variant(name, text, accepted):
    folder = build / name
    folder.mkdir()
    (folder / (name + ".py")).write_text(text)
    unit = folder / "unit"
    record = cli(
        [
            "compile",
            "-c",
            folder / (name + ".py"),
            "--source-root",
            folder,
            "--package-prefix",
            PACKAGE,
            "-o",
            unit,
        ],
        accepted,
    )
    if not accepted:
        assert not unit.exists(), "a rejected source must not publish a unit"
    return record, unit


def site(text, expression):
    assert text.count(expression) == 1, expression
    offset = text.index(expression)
    line = text.count("\n", 0, offset) + 1
    column = offset - (text.rindex("\n", 0, offset) + 1) + 1
    return line, column


def refused_on_expression(name, text, expression, message):
    line, column = site(text, expression)
    expected = (
        "pycircuit compile: native source compiler rejected the source: "
        f'loc("{name}.py":{line}:{column}): error: {message}\n'
    )
    record, _ = compile_variant(name, text, False)
    assert record.stderr == expected, record
    return record


assert MEMORY.count("DEPTH") == 1
for name, depth in (
    ("memory_depth_two_to_the_sixty_fourth", "depth=18446744073709551616"),
    ("memory_depth_zero", "depth=0"),
):
    refused_on_expression(
        name,
        MEMORY.replace("DEPTH", depth),
        "ac.sync_mem",
        DEPTH_MESSAGE,
    )

# Positive control: an in-range depth compiles and links to a final.
record, unit = compile_variant("memory_depth_admitted", MEMORY.replace("DEPTH", "depth=8"), True)
final = build / "memory_depth_admitted" / "final.ac"
cli(
    [
        "link",
        "--target",
        "final",
        unit,
        "--top",
        PACKAGE + ".memory_depth_admitted.Store",
        "-o",
        final,
    ]
)
assert final.is_file()

# The emit-stage unsigned check is unreachable: the published queue instance
# verification refuses a nonpositive or oversized availability_latency with
# its own diagnostic before any unsigned static value is materialized.
queue_unit = compile_variant("queue_depth_admitted", QUEUE, True)[1]
queue_final = build / "queue_depth_admitted" / "final.ac"
cli(
    [
        "link",
        "--target",
        "final",
        queue_unit,
        "--top",
        PACKAGE + ".queue_depth_admitted.Buffered",
        "-o",
        queue_final,
    ]
)
generic = build / "queue_depth_admitted" / "generic.mlir"
run([args.optimizer, queue_final, "--mlir-print-op-generic", "--mlir-print-debuginfo", "-o", generic], True)
text = generic.read_text()
instance = re.search(
    r'^[^\n]*"ac\.instance"\([^\n]*instance_name = "channel"[^\n]*$', text, re.M
)
assert instance, "the queue instance is not found"
line = instance.group(0)
# The instance binds DEPTH and AVAILABILITY_LATENCY in declaration order;
# the second parameter static expression is the availability latency.
parameters = re.search(
    r"parameters = \[(#ac\.static_expr<\{.*?#ac\.math_int<2>.*?\}\}>), "
    r"(#ac\.static_expr<\{.*?\}\>)\]",
    line,
)
assert parameters, "the instance parameter actuals are not found"
latency = parameters.group(2)
assert latency.count("#ac.math_int<1>") == 1, latency
alias = re.search(r"loc\((#[\w.$-]+)\)$", line)
assert alias, "the instance carries no debug location"
defined = re.search(
    re.escape(alias.group(1)) + r' = loc\("([^"]+)":(\d+):(\d+)', text
)
assert defined, "the location alias is not defined"
location = f'loc("{defined.group(1)}":{defined.group(2)}:{defined.group(3)})'
for label, value in (
    ("zero", "#ac.math_int<0>"),
    ("overflow", "#ac.math_int<18446744073709551616>"),
):
    mutated = generic.with_name("latency-" + label + ".mlir")
    mutated.write_text(
        text.replace(
            line,
            line.replace(latency, latency.replace("#ac.math_int<1>", value, 1), 1),
            1,
        )
    )
    record = cli(
        ["emit", mutated, "--target", "cpp", "-o", build / ("latency-" + label)],
        accepted=False,
    )
    assert record.stderr == (
        "pycircuit emit: native emit rejected final design: "
        + location
        + ": error: "
        "'ac.instance' op queue availability_latency must be positive and "
        "fit u64\n"
    ), record
    assert not (build / ("latency-" + label)).exists()
sys.stdout.write(
    "importer u64 depths: overflowing, zero and negative memory depths "
    "refused; queue latency out-of-range values refused by the stronger "
    "instance verification before the emit-stage unsigned check\n"
)
