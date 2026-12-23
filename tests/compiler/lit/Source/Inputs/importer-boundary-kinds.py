"""A mathematical Module output boundary requires known Integer kinds.

Returning a fixed-bits value through an output whose declared width differs
needs an exact integer conversion; a source whose own kind is unknown (the
authored output annotation carries no source kind) is refused fail-closed.
The diagnostic is reported at the transported capture. An equal-width return
is the positive control and links to a final.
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
build = Path(tempfile.mkdtemp(prefix="importer-boundary-", dir=scratch))
env = dict(
    os.environ,
    PYTHONPATH=str(repo / "python"),
    PYTHONDONTWRITEBYTECODE="1",
    PYCIRCUIT_SOURCE_COMPILER=args.source_compiler,
    PYCIRCUIT_LINKER=args.linker,
    PYCIRCUIT_EMITTER=args.emitter,
)
commands = []
PACKAGE = "importer_boundary"

KINDS = "mathematical boundary requires known Integer source and destination kinds"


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


# A narrow input widened through a wider declared output needs a conversion
# the authored output annotation cannot authorize.
refused(
    "output_widening_without_kind",
    (
        "import pycircuit as ac\n"
        "\n"
        "\n"
        "@ac.module\n"
        "def Top(a: ac.u4) -> {\"out\": ac.u8}:\n"
        '    return {"out": a}\n'
    ),
    KINDS,
)
refused(
    "output_narrowing_without_kind",
    (
        "import pycircuit as ac\n"
        "\n"
        "\n"
        "@ac.module\n"
        "def Top(a: ac.u8) -> {\"out\": ac.u4}:\n"
        '    return {"out": a}\n'
    ),
    KINDS,
)
accepted_variant(
    "output_equal_width",
    (
        "import pycircuit as ac\n"
        "\n"
        "\n"
        "@ac.module\n"
        "def Top(a: ac.u8) -> {\"out\": ac.u8}:\n"
        '    return {"out": a}\n'
    ),
)
sys.stdout.write(
    "importer boundary kinds: width-changing outputs without known Integer "
    "kinds refused; the equal-width return links to a final\n"
)
