"""Integer instance parameter arity is checked fail-closed at structured link.

The importer materializes every declared integer default into the instance's
actuals, so an authored Python design cannot produce a mismatch. The check is
pinned the way malformed published units reach it: a correctly compiled unit
is edited so that its instance carries one actual fewer than the callee
declares, and the structured link refuses it. The untouched unit links to a
final as the control.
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
build = Path(tempfile.mkdtemp(prefix="importer-arity-", dir=scratch))
env = dict(
    os.environ,
    PYTHONPATH=str(repo / "python"),
    PYTHONDONTWRITEBYTECODE="1",
    PYCIRCUIT_SOURCE_COMPILER=args.source_compiler,
    PYCIRCUIT_LINKER=args.linker,
    PYCIRCUIT_EMITTER=args.emitter,
)
commands = []
PACKAGE = "importer_arity"

DESIGN = (
    "import pycircuit as ac\n"
    "\n"
    "\n"
    "@ac.module\n"
    "def Wide(*, WIDTH: int = 4, DEPTH: int = 2) -> {\"out\": ac.u8}:\n"
    "    return {\"out\": 0}\n"
    "\n"
    "\n"
    "@ac.module\n"
    "def Top(data: ac.u8) -> None:\n"
    "    child = Wide(WIDTH=4, DEPTH=2)\n"
)
SECOND_ACTUAL = (
    ', #ac.static_expr<{kind = "literal", value = {kind = "integer", '
    'value = #ac.math_int<2>}}>'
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


def compile_unit():
    folder = build / "design"
    folder.mkdir()
    (folder / "arity.py").write_text(DESIGN)
    unit = folder / "unit"
    cli(
        [
            "compile",
            "-c",
            folder / "arity.py",
            "--source-root",
            folder,
            "--package-prefix",
            PACKAGE,
            "-o",
            unit,
        ]
    )
    return unit


unit = compile_unit()

# Control: the untouched unit links to a final.
final = build / "control.ac"
cli(
    [
        "link",
        "--target",
        "final",
        unit,
        "--top",
        PACKAGE + ".arity.Top",
        "-o",
        final,
    ]
)
assert final.is_file()

# The published body is edited so the instance binds one actual for two
# declared integer parameters. The structured link stages the body under a
# private directory; the staged line and column of the instance are derived
# from the edited text itself.
body = unit / "arity.acir"
text = body.read_text()
assert text.count(SECOND_ACTUAL) == 1, "the second actual is not unique"
mutated = text.replace(SECOND_ACTUAL, "", 1)
body.write_text(mutated)
instance_lines = [
    (index, line)
    for index, line in enumerate(mutated.splitlines(), start=1)
    if "ac.source.instance" in line
]
assert len(instance_lines) == 1, instance_lines
line, instance = instance_lines[0]
column = instance.index("ac.source.instance") + 1
pattern = (
    r"pycircuit link: native GFIR link rejected the unit set: "
    r'loc\("[^"]*/0\.body\.acir":'
    + re.escape(f"{line}:{column}")
    + r"\): error: 'ac\.source\.instance' op integer instance parameter arity "
    r"mismatch\n"
)
record = cli(
    [
        "link",
        "--target",
        "final",
        unit,
        "--top",
        PACKAGE + ".arity.Top",
        "-o",
        build / "mutated.ac",
    ],
    accepted=False,
)
assert re.fullmatch(pattern, record.stderr), record
assert not (build / "mutated.ac").exists()
sys.stdout.write(
    "importer parameter arity: an instance with fewer integer actuals than "
    "declared parameters is refused at the staged instance\n"
)
