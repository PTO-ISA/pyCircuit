"""A Rule or Method guard cannot call a Method (new importer, fail-closed).

The guard reader refuses any Method call in the guard predicate, including a
call on a child instance handle, and reports it at the offending call
expression in the authored source. A guard over plain state is the positive
control.
"""

import argparse
import json
import os
import subprocess
import sys
import tempfile
from pathlib import Path

parser = argparse.ArgumentParser()
for name in ("repo", "source-compiler", "linker", "emitter", "scratch"):
    parser.add_argument("--" + name, required=True)
args = parser.parse_args()
repo = Path(args.repo).resolve()
scratch = Path(args.scratch).resolve()
scratch.mkdir(parents=True, exist_ok=True)
build = Path(tempfile.mkdtemp(prefix="importer-guard-", dir=scratch))
env = dict(
    os.environ,
    PYTHONPATH=str(repo / "python"),
    PYTHONDONTWRITEBYTECODE="1",
    PYCIRCUIT_SOURCE_COMPILER=args.source_compiler,
    PYCIRCUIT_LINKER=args.linker,
    PYCIRCUIT_EMITTER=args.emitter,
)
commands = []
PACKAGE = "importer_guard"

COUNTER = (
    "import pycircuit as ac\n"
    "\n"
    "\n"
    "@ac.module\n"
    "def Counter():\n"
    "    count: ac.u8 = 0\n"
    "\n"
    "    @ac.method\n"
    "    def read() -> ac.u8:\n"
    "        return count\n"
    "\n"
    "\n"
    "@ac.module\n"
    "def Top(flag: bool) -> None:\n"
    "    left = Counter()\n"
    "\n"
    "    @ac.rule(guard=lambda: CALL)\n"
    "    def advance() -> None:\n"
    "        count = left.read()\n"
)
GUARD_CALL = "guard cannot call a Method"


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


def accepted_variant(name, text):
    record, unit = compile_variant(name, text, True)
    final = build / name / "final.ac"
    cli(
        [
            "link",
            "--target",
            "final",
            unit,
            "--top",
            PACKAGE + "." + name + ".Top",
            "-o",
            final,
        ]
    )
    assert final.is_file()
    return record


assert COUNTER.count("CALL") == 1
refused_on_expression(
    "rule_guard_calls_instance_method",
    COUNTER.replace("CALL", "left.read() != 0"),
    "left.read() != 0",
    GUARD_CALL,
)
refused_on_expression(
    "rule_guard_calls_instance_method_behind_test",
    COUNTER.replace("CALL", "flag and left.read() != 0"),
    "left.read() != 0",
    GUARD_CALL,
)
POSITIVE = (
    "import pycircuit as ac\n"
    "\n"
    "\n"
    "@ac.module\n"
    "def Counter():\n"
    "    count: ac.u8 = 0\n"
    "\n"
    "    @ac.method\n"
    "    def read() -> ac.u8:\n"
    "        return count\n"
    "\n"
    "\n"
    "@ac.module\n"
    "def Top(flag: bool) -> None:\n"
    "    left = Counter()\n"
    "\n"
    "    @ac.rule(guard=lambda: flag)\n"
    "    def advance() -> None:\n"
    "        count = left.read()\n"
)
accepted_variant("rule_guard_over_input", POSITIVE)
sys.stdout.write(
    "importer guard: Method calls in Rule guards refused at the call "
    "expression; an input predicate guard links to a final\n"
)
