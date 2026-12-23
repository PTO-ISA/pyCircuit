"""A live static call reference to a materialized source constant is refused.

The historical mutation recipe (rewrite a published parameter default that was
materialized from a module-level constant back into a static call) still
rejects at the structured link, but the current diagnostic fires earlier and
with new text: the static evaluation of the call now refuses the reference
("unresolved hardware static expression") before the constant-retirement
audit ("source constant has a remaining semantic reference", which also lost
its historical "after literal materialization" suffix) can observe it. This
driver pins the current rejection of the historical trigger and keeps the
clean unit as the control.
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
build = Path(tempfile.mkdtemp(prefix="importer-constant-", dir=scratch))
verified = build / "verified"
verified.mkdir()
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
PACKAGE = "importer_constant"

PROVIDER = (
    "import pycircuit as ac\n"
    "VALUE = 7\n"
    "\n"
    "\n"
    "@ac.module\n"
    "def Generic(value: ac.u8, *, UNUSED: int = VALUE) -> {\"out\": ac.u8}:\n"
    "    return {\"out\": value}\n"
)
LITERAL = (
    'default = #ac.static_expr<{kind = "literal", '
    'value = {kind = "integer", value = #ac.math_int<7>}}>'
)
CALL = (
    'default = #ac.static_expr<{kind = "call", '
    "callee = @importer_constant.provider.VALUE, arguments = []}>"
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


folder = build / "design"
folder.mkdir()
(folder / "provider.py").write_text(PROVIDER)
unit = folder / "unit"
cli(
    [
        "compile",
        "-c",
        folder / "provider.py",
        "--source-root",
        folder,
        "--package-prefix",
        PACKAGE,
        "-o",
        unit,
    ]
)

# Control: the clean unit links to a final.
final = build / "control.ac"
cli(
    [
        "link",
        "--target",
        "final",
        unit,
        "--top",
        PACKAGE + ".provider.Generic",
        "-o",
        final,
    ]
)
assert final.is_file()

# The historical mutation: the materialized literal default becomes a live
# static call to the source constant, in the published body and header.
for name in ("provider.acir", "provider.interface.acir"):
    path = unit / name
    text = path.read_text()
    assert text.count(LITERAL) == 1, (name, text.count(LITERAL))
    path.write_text(text.replace(LITERAL, CALL, 1))
    run([args.optimizer, path, "-o", verified / name], True)

# The staged module line and column are derived from the edited body.
body = (unit / "provider.acir").read_text()
lines = [
    (index, row)
    for index, row in enumerate(body.splitlines(), start=1)
    if "ac.source.module" in row
]
assert len(lines) == 1, lines
line, row = lines[0]
column = row.index("ac.source.module") + 1
pattern = (
    r"pycircuit link: native GFIR link rejected the unit set: "
    r'loc\("[^"]*/0\.body\.acir":'
    + re.escape(f"{line}:{column}")
    + r"\): error: 'ac\.source\.module' op unresolved hardware static expression\n"
)
record = cli(
    [
        "link",
        "--target",
        "final",
        unit,
        "--top",
        PACKAGE + ".provider.Generic",
        "-o",
        build / "mutated.ac",
    ],
    accepted=False,
)
assert re.fullmatch(pattern, record.stderr), record
assert not (build / "mutated.ac").exists()
sys.stdout.write(
    "importer constants: a live static call to a materialized source "
    "constant is refused at link by the static expression evaluator\n"
)
