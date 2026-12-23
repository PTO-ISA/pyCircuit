"""Rule/Method decorator options are read fail-closed by the new importer.

Only a first guard=lambda keyword is admitted. Any other option name, and a
second guard, is refused with one fail-closed diagnostic reported at the
decorator's transported capture. A plain guarded Rule is the positive
control.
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
build = Path(tempfile.mkdtemp(prefix="importer-decorator-", dir=scratch))
env = dict(
    os.environ,
    PYTHONPATH=str(repo / "python"),
    PYTHONDONTWRITEBYTECODE="1",
    PYCIRCUIT_SOURCE_COMPILER=args.source_compiler,
    PYCIRCUIT_LINKER=args.linker,
    PYCIRCUIT_EMITTER=args.emitter,
)
commands = []
PACKAGE = "importer_decorator"

UNSUPPORTED = "duplicate or unsupported Rule/Method decorator option"
HEADER = (
    "import pycircuit as ac\n"
    "\n"
    "\n"
    "@ac.module\n"
    "def Top(flag: bool) -> None:\n"
    "    count: ac.u8 = 0\n"
    "\n"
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


ADVANCE = "    @ac.rule\n    def advance() -> None:\n        count = count + 1\n"
refused(
    "rule_unknown_option",
    HEADER + "    @ac.rule(priority=1)\n    def advance() -> None:\n        count = count + 1\n",
    UNSUPPORTED,
)
refused(
    "rule_duplicate_guard",
    HEADER
    + "    @ac.rule(guard=lambda: flag, guard=lambda: flag)\n"
    "    def advance() -> None:\n"
    "        count = count + 1\n",
    UNSUPPORTED,
)
refused(
    "method_unknown_option",
    HEADER
    + "    @ac.method(scope=1)\n"
    "    def read() -> ac.u8:\n"
    "        return count\n",
    UNSUPPORTED,
)
accepted_variant(
    "rule_single_guard",
    HEADER + "    @ac.rule(guard=lambda: flag)\n    def advance() -> None:\n        count = count + 1\n",
)
sys.stdout.write(
    "importer decorator options: unknown, duplicate and Method options "
    "refused; a single guard admitted\n"
)
