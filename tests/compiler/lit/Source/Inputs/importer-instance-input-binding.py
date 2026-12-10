"""Instance bindings must name exactly the callee's inputs (fail-closed).

A primitive leaf instance binds through one keyword-only call after its
allocation; the importer reports every omitted input by its declared name.
The complete binding is the positive control and is linked through the
structured chain to a final.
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
build = Path(tempfile.mkdtemp(prefix="importer-instance-input-", dir=scratch))
env = dict(
    os.environ,
    PYTHONPATH=str(repo / "python"),
    PYTHONDONTWRITEBYTECODE="1",
    PYCIRCUIT_SOURCE_COMPILER=args.source_compiler,
    PYCIRCUIT_LINKER=args.linker,
    PYCIRCUIT_EMITTER=args.emitter,
)
commands = []
PACKAGE = "importer_instance_input"

REGISTER = (
    "import pycircuit as ac\n"
    "from pycircuit import dffe\n"
    "\n"
    "\n"
    "@ac.module\n"
    "def Top(clk: bool, rst: bool, en: bool, data: ac.u8) -> {\"q\": ac.u8}:\n"
    "    state = dffe(T=ac.u8)\n"
    "    BIND\n"
    "    return {\"q\": state.q}\n"
)
BIND = "state(clk=clk, rst=rst, en=en, d=data, init=0)\n"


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


assert REGISTER.count("BIND") == 1
for name, binding, omitted in (
    ("register_missing_data", "state(clk=clk, rst=rst, en=en, init=0)\n", "d"),
    ("register_missing_enable", "state(clk=clk, rst=rst, d=data, init=0)\n", "en"),
    ("register_missing_init", "state(clk=clk, rst=rst, en=en, d=data)\n", "init"),
):
    refused(
        name,
        REGISTER.replace("BIND", binding),
        "missing instance input '" + omitted + "'",
    )
accepted_variant("register_complete_binding", REGISTER.replace("BIND", BIND))
sys.stdout.write(
    "importer instance inputs: omitted dffe inputs reported by name; the "
    "complete binding links to a final\n"
)
