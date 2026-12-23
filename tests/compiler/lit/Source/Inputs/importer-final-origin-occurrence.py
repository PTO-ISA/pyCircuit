"""Final source map origins must be valid Occurrence values.

At the head the final source-map collector runs in the native emitter, so the
historical enum-unit trigger is now a final-design rejection: a published
final is rendered in generic form, its nominal struct declaration is given a
tampered ac.origin (the string "wrong", as in the historical system test),
and emit refuses the design for both targets. The untouched final emits for
both targets as the control.
"""

import argparse
import json
import os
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
private = tempfile.TemporaryDirectory(prefix="importer-origin-", dir=scratch)
root = Path(private.name)
source, units = root / "source", root / "units"
source.mkdir()
units.mkdir()
PACKAGE = "importer_origin"

SOURCES = {
    "records.py": (
        "import pycircuit as ac\n"
        "\n"
        "\n"
        "@ac.struct\n"
        "class Parcel:\n"
        "    flag: ac.u1\n"
    ),
    "main.py": (
        "import pycircuit as ac\n"
        f"from {PACKAGE}.records import Parcel\n"
        "\n"
        "\n"
        "@ac.module\n"
        'def Top(flag: bool) -> {"out": Parcel}:\n'
        '    return {"out": Parcel(flag=flag)}\n'
    ),
}
for name, text in SOURCES.items():
    (source / name).write_text(text)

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
    (scratch / "commands.json").write_text(json.dumps(commands, indent=2) + "\n")
    assert "Assertion failed" not in result.stderr, record
    assert "Traceback" not in result.stderr, record
    assert result.returncode == (0 if accepted else 1), record
    return record


def cli(arguments, accepted=True):
    record = run([sys.executable, "-m", "pycircuit.cli", *arguments], accepted)
    if accepted:
        assert record["stdout"] == "", record
    return record


def compile_unit(name, imports=()):
    arguments = [
        "compile",
        "-c",
        source / name,
        "--source-root",
        source,
        "--package-prefix",
        PACKAGE,
        "-o",
        units / Path(name).stem,
    ]
    for unit in imports:
        arguments.extend(("-I", unit))
    cli(arguments)


def unit(name):
    return units / Path(name).stem


compile_unit("records.py")
compile_unit("main.py", (unit("records.py"),))
final = root / "program.ac"
cli(
    [
        "link",
        unit("records.py"),
        unit("main.py"),
        "--top",
        PACKAGE + ".main.Top",
        "--target",
        "final",
        "-o",
        final,
    ]
)

# Control: the untouched final publishes for both emit targets.
for target in ("cpp", "verilog"):
    output = root / ("control-" + target)
    cli(["emit", final, "--target", target, "-o", output])
    assert (output / "generated.json").is_file()

generic = root / "program.generic.mlir"
run(
    [
        args.optimizer,
        final,
        "--mlir-print-op-generic",
        "--mlir-print-debuginfo",
        "-o",
        generic,
    ],
    True,
)
canonical = generic.read_text()
STRUCT = (
    '"ac.struct"() <{fields = [{name = "flag", type = !ac.bits<1>}], '
    'sym_name = "' + PACKAGE + '.records.Parcel"}> '
    '{ac.declaration_role = "definition", '
    'ac.source_owner = {package = "' + PACKAGE + '", path = "records.py"}}'
)
assert canonical.count(STRUCT) == 1, "the struct declaration is not unique"
tampered = canonical.replace(
    STRUCT, STRUCT[:-1] + ', ac.origin = "wrong"}', 1
)
assert tampered != canonical

REJECTED = "final source map origin is not a valid Occurrence"
bad = root / "tampered.ac"
bad.write_text(tampered)
for target in ("cpp", "verilog"):
    output = root / ("tampered-" + target)
    record = cli(["emit", bad, "--target", target, "-o", output], accepted=False)
    assert record["stderr"] == (
        "pycircuit emit: native emit rejected final design: error: "
        + REJECTED
        + "\n"
    ), record
    assert not output.exists()
sys.stdout.write(
    "importer final origins: a non-Occurrence declaration origin is refused "
    "for both emit targets while the clean final still publishes\n"
)
