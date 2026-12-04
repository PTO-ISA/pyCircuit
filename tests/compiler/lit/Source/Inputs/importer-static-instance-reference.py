"""Static instance references (ac.instance_ref) are declared fail-closed.

The declaration scan admits exactly one plain Module-body assignment of a
fresh Name; every deviation is refused at the authored statement: references
after the Module return, non-fresh bindings, annotated or tuple targets,
rebinding or aliasing the reference, shadowing it with a callable formal,
redeclaring it as a function, and declaring one inside an ordered body. Each
rejection is pinned at its exact source location.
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
build = Path(tempfile.mkdtemp(prefix="importer-ref-", dir=scratch))
env = dict(
    os.environ,
    PYTHONPATH=str(repo / "python"),
    PYTHONDONTWRITEBYTECODE="1",
    PYCIRCUIT_SOURCE_COMPILER=args.source_compiler,
    PYCIRCUIT_LINKER=args.linker,
    PYCIRCUIT_EMITTER=args.emitter,
)
commands = []
PACKAGE = "importer_ref"

PEER = (
    "import pycircuit as ac\n"
    "\n"
    "\n"
    "@ac.module\n"
    "def Peer():\n"
    "    count: ac.u8 = 0\n"
    "\n"
    "    @ac.method\n"
    "    def read() -> ac.u8:\n"
    "        return count\n"
    "\n"
    "\n"
    "@ac.module\n"
    "def Top():\n"
    "    peer = Peer()\n"
    "EXTRA\n"
)
DECLARE = '    ref = ac.instance_ref(Peer, "peer")\n'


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


def refused_on_expression(name, text, expression, message, column_offset=0):
    line, column = site(text, expression)
    column += column_offset
    expected = (
        "pycircuit compile: native source compiler rejected the source: "
        f'loc("{name}.py":{line}:{column}): error: {message}\n'
    )
    record, _ = compile_variant(name, text, False)
    assert record.stderr == expected, record
    return record


assert PEER.count("EXTRA") == 1
cases = [
    (
        "declaration_after_module_return",
        PEER.replace(
            "EXTRA",
            DECLARE
            + "\n"
            + '    return {"out": 0}\n'
            + '    late = ac.instance_ref(Peer, "peer")\n',
        ).replace("def Top():", 'def Top() -> {"out": ac.u8}:'),
        "late = ac.instance_ref",
        "static instance reference declaration after Module return is "
        "unsupported",
    ),
    (
        "reference_needs_fresh_binding",
        PEER.replace(
            "EXTRA", '    peer = ac.instance_ref(Peer, "peer")\n'
        ),
        "peer = ac.instance_ref",
        "static instance reference requires a fresh immutable binding",
    ),
    (
        "annotated_target",
        PEER.replace("EXTRA", "    ref: ac.u8 = ac.instance_ref(Peer, \"peer\")\n"),
        "ref: ac.u8 = ac.instance_ref",
        "instance_ref requires one unannotated immutable Module-body Name",
    ),
    (
        "tuple_target",
        PEER.replace(
            "EXTRA", '    first, second = ac.instance_ref(Peer, "peer")\n'
        ),
        "first, second = ac.instance_ref",
        "instance_ref requires one unannotated immutable Module-body Name",
    ),
    (
        "reference_is_immutable",
        PEER.replace("EXTRA", DECLARE + "    ref = 0\n"),
        "ref = 0",
        "static instance reference is immutable and receiver-only",
    ),
    (
        "reference_shadowed_by_formal",
        PEER.replace(
            "EXTRA",
            DECLARE
            + "\n"
            + "    @ac.method\n"
            + "    def probe(ref: ac.u8) -> ac.u8:\n"
            + "        return ref\n",
        ),
        "ref: ac.u8) -> ac.u8",
        "static instance reference cannot be shadowed by a callable argument",
    ),
    (
        "reference_rebound_by_declaration",
        PEER.replace(
            "EXTRA", DECLARE + "\n" + "    def ref():\n" + "        return 0\n"
        ),
        "def ref():",
        "static instance reference cannot be rebound by a declaration",
    ),
    (
        "rule_local_declaration",
        PEER.replace(
            "EXTRA",
            DECLARE
            + "\n"
            + "    @ac.rule\n"
            + "    def step() -> None:\n"
            + '        local = ac.instance_ref(Peer, "peer")\n',
        ),
        "local = ac.instance_ref",
        "instance_ref declaration requires direct Module-body assignment",
        8,
    ),
]
for name, text, expression, message, *offset in cases:
    refused_on_expression(
        name, text, expression, message, offset[0] if offset else 0
    )
sys.stdout.write(
    "importer static instance references: placement, freshness, target, "
    "immutability, shadowing, rebinding and body-local declarations refused\n"
)
