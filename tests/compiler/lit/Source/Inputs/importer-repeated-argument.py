"""A direct module argument cannot be supplied twice.

The direct-call binder of the new importer keeps static integer parameters
keyword-only and reconstructs the positional order; a keyword that collides
with an already bound positional formal is refused. The same collision in a
plain module (without integer parameters) is caught earlier by the generic
callable-argument check, which this driver also pins for contrast. The
clean instantiation is the positive control.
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
for name in ("repo", "source-compiler", "linker", "emitter", "scratch"):
    parser.add_argument("--" + name, required=True)
args = parser.parse_args()
repo = Path(args.repo).resolve()
scratch = Path(args.scratch).resolve()
scratch.mkdir(parents=True, exist_ok=True)
build = Path(tempfile.mkdtemp(prefix="importer-repeated-", dir=scratch))
env = dict(
    os.environ,
    PYTHONPATH=str(repo / "python"),
    PYTHONDONTWRITEBYTECODE="1",
    PYCIRCUIT_SOURCE_COMPILER=args.source_compiler,
    PYCIRCUIT_LINKER=args.linker,
    PYCIRCUIT_EMITTER=args.emitter,
)
commands = []
PACKAGE = "importer_repeated"

PARAMETERIZED = (
    "import pycircuit as ac\n"
    "\n"
    "\n"
    "@ac.module\n"
    "def Child(seed: ac.u8, *, WIDTH: int = 4) -> {\"out\": ac.u8}:\n"
    '    return {"out": seed}\n'
    "\n"
    "\n"
    "@ac.module\n"
    "def Top(data: ac.u8) -> None:\n"
    "    child = Child(data, seed=data)\n"
)
PLAIN = (
    "import pycircuit as ac\n"
    "\n"
    "\n"
    "@ac.module\n"
    "def Child(a: ac.u8, b: ac.u8) -> {\"out\": ac.u8}:\n"
    '    return {"out": a}\n'
    "\n"
    "\n"
    "@ac.module\n"
    "def Top(data: ac.u8) -> None:\n"
    "    child = Child(data, a=data)\n"
)
REPEATED = "repeated direct module argument"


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


def refused(name, text, message):
    pattern = (
        r"pycircuit compile: native source compiler rejected the source: "
        r'loc\("[^"]*/'
        + re.escape(name)
        + r'\.transport\.mlir":1:1\): error: '
        + re.escape(message)
        + r"\n"
    )
    record, _ = compile_variant(name, text, False)
    assert re.fullmatch(pattern, record.stderr), record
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


refused("parameterized_child_repeated_argument", PARAMETERIZED, REPEATED)
refused("plain_child_repeated_argument", PLAIN, "duplicate callable argument")
accepted_variant(
    "parameterized_child_clean",
    PARAMETERIZED.replace("child = Child(data, seed=data)", "child = Child(data)"),
)
sys.stdout.write(
    "importer repeated arguments: a positional/keyword collision refuses the "
    "direct module call; the clean instantiation links to a final\n"
)
