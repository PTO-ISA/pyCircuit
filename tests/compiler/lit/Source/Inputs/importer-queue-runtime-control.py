"""Queue allocation under runtime control is refused by the importer.

The graph inference walk of the new importer treats an if statement, a
conditional expression and a loop as runtime control; a queue allocation
inside any of them is structural work and is refused fail-closed. The
diagnostic is reported at the transported capture, so only the file name
part of the location is pinned. An unconditional allocation is the
positive control and is linked through the structured chain to a final.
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
build = Path(tempfile.mkdtemp(prefix="importer-queue-", dir=scratch))
env = dict(
    os.environ,
    PYTHONPATH=str(repo / "python"),
    PYTHONDONTWRITEBYTECODE="1",
    PYCIRCUIT_SOURCE_COMPILER=args.source_compiler,
    PYCIRCUIT_LINKER=args.linker,
    PYCIRCUIT_EMITTER=args.emitter,
)
commands = []
PACKAGE = "importer_queue"

UNDER_CONTROL = "queue allocation under runtime control is unsupported"
HEADER = (
    "import pycircuit as ac\n"
    "\n"
    "\n"
    "@ac.module\n"
    "def Top(flag: bool) -> None:\n"
)
ALLOCATE = "    depth = ac.queue[ac.u8](depth=2, latency=1)\n"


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
    # The importer reports at the transported capture, whose directory is
    # private to the compile; the rest of the line is pinned byte for byte.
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


refused(
    "queue_under_if_statement",
    HEADER + "    if flag:\n" + ALLOCATE.replace("    depth", "        depth"),
    UNDER_CONTROL,
)
refused(
    "queue_under_while_loop",
    HEADER + "    while flag:\n" + ALLOCATE.replace("    depth", "        depth"),
    UNDER_CONTROL,
)
refused(
    "queue_in_conditional_expression",
    HEADER
    + "    depth = ac.queue[ac.u8](depth=2, latency=1) if flag else "
    "ac.queue[ac.u8](depth=4, latency=1)\n",
    UNDER_CONTROL,
)
accepted_variant("queue_unconditional", HEADER + ALLOCATE)
sys.stdout.write(
    "importer queue runtime control: allocations under branch and loop "
    "control refused, unconditional allocation linked to a final\n"
)
