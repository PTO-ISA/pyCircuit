"""Indexed assignment targets require a table payload.

An index step in an assignment path is a table row write: the module-body
statement lowering refuses it for bits payloads ("Table payload") and the
structured pure helper lowering refuses it for bits formals and locals
("table"). Both diagnostics are reported at the transported capture. A real
table row write in a Rule is the positive control and links to a final.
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
build = Path(tempfile.mkdtemp(prefix="importer-indexed-", dir=scratch))
env = dict(
    os.environ,
    PYTHONPATH=str(repo / "python"),
    PYTHONDONTWRITEBYTECODE="1",
    PYCIRCUIT_SOURCE_COMPILER=args.source_compiler,
    PYCIRCUIT_LINKER=args.linker,
    PYCIRCUIT_EMITTER=args.emitter,
)
commands = []
PACKAGE = "importer_indexed"

TABLE_PAYLOAD = "indexed assignment requires a Table payload"
HELPER_TABLE = "indexed assignment requires a table"

MODULE_LOCAL = (
    "import pycircuit as ac\n"
    "\n"
    "\n"
    "@ac.module\n"
    "def Top(data: ac.u8) -> None:\n"
    "    holder: ac.u8 = 0\n"
    "\n"
    "    @ac.rule\n"
    "    def step() -> None:\n"
    "        local = holder\n"
    "        local[0] = 1\n"
)
HELPER_FORMAL = (
    "from pycircuit import module, u8, u3\n"
    "\n"
    "\n"
    "def update(value: u8, idx: u3) -> u8:\n"
    "    value[idx] = 1\n"
    "    return value\n"
    "\n"
    "\n"
    "@module\n"
    "def Top(seed: u8, idx: u3) -> u8:\n"
    "    holder: u8 = 0\n"
    "    return update(holder, idx)\n"
)
HELPER_LOCAL = (
    "from pycircuit import module, u8, u3\n"
    "\n"
    "\n"
    "def update(seed: u8, idx: u3) -> u8:\n"
    "    local = seed\n"
    "    local[idx] = 1\n"
    "    return local\n"
    "\n"
    "\n"
    "@module\n"
    "def Top(seed: u8, idx: u3) -> u8:\n"
    "    holder: u8 = 0\n"
    "    return update(holder, idx)\n"
)
TABLE_WRITE = (
    "import pycircuit as ac\n"
    "\n"
    "\n"
    "@ac.module\n"
    "def Top() -> None:\n"
    "    entries: ac.table[2, ac.u2] = (1, 2)\n"
    "\n"
    "    @ac.rule\n"
    "    def step() -> None:\n"
    "        entries[0] = 3\n"
)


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
    graph = build / name / "gfir"
    cli(
        [
            "link",
            "--target",
            "gfir",
            unit,
            "--top",
            PACKAGE + "." + name + ".Top",
            "-o",
            graph,
        ]
    )
    final = build / name / "final.ac"
    cli(["link", "--from-gfir", graph, "--target", "final", "-o", final])
    assert final.is_file()
    return record


refused("module_local_indexed_assignment", MODULE_LOCAL, TABLE_PAYLOAD)
refused("helper_formal_indexed_assignment", HELPER_FORMAL, HELPER_TABLE)
refused("helper_local_indexed_assignment", HELPER_LOCAL, HELPER_TABLE)
accepted_variant("table_row_write", TABLE_WRITE)
sys.stdout.write(
    "importer indexed assignment: bits index writes refused in module "
    "locals and pure helpers; a table row write links to a final\n"
)
