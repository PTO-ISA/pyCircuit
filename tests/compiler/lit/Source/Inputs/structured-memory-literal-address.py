"""A literal address of a memory call in a structured ordered body compiles.

The address of a request or a write carries no type hint, so the frontend
lowers a literal address as the expression it is and keeps its own width;
the data takes the width of the element.
"""

from __future__ import annotations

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
build = Path(tempfile.mkdtemp(prefix="memory-literal-address-", dir=scratch))
env = dict(
    os.environ,
    PYTHONPATH=str(repo / "python"),
    PYTHONDONTWRITEBYTECODE="1",
    PYCIRCUIT_SOURCE_COMPILER=args.source_compiler,
    PYCIRCUIT_LINKER=args.linker,
    PYCIRCUIT_EMITTER=args.emitter,
)
commands = []

MODULE = """import pycircuit as ac


@ac.module
def Store():
    memory = ac.sync_mem[ac.u8](depth=8)
    address: ac.u8 = 0

    @ac.rule
    def access() -> None:
"""


def compile_case(name, body):
    folder = build / name
    folder.mkdir()
    (folder / "store.py").write_text(MODULE + body)
    result = subprocess.run(
        [
            sys.executable,
            "-m",
            "pycircuit.cli",
            "compile",
            "-c",
            "store.py",
            "--source-root",
            str(folder),
            "--package-prefix",
            f"literal_{name}",
            "--ir",
            "sac",
            "-o",
            str(folder / "sac"),
        ],
        cwd=folder,
        env=env,
        text=True,
        capture_output=True,
        timeout=600,
    )
    commands.append(
        {"case": name, "exit_status": result.returncode, "text": result.stdout + result.stderr}
    )
    assert result.returncode == 0, commands[-1]
    assert "Traceback" not in result.stderr, commands[-1]
    text = (folder / "sac" / "store.sac").read_text()
    return text[text.index("sac.rule @access") :]


def operands(rule, interface):
    # The operands of the one call of the access Rule, and whether each is
    # a literal, with its value.
    call = re.search(r'sac\.call %\S+\["' + interface + r'"\]\(([^)]*)\)', rule)
    assert call, rule
    found = []
    for operand in call.group(1).split(", "):
        literal = re.search(
            re.escape(operand) + r' = "ac\.bits\.constant"\(\) <\{value = #ac\.math_int<(\d+)>\}',
            rule,
        )
        found.append(None if literal is None else int(literal.group(1)))
    return found


# The address is a literal of more than one bit; the data is one too.
assert operands(compile_case("request", "        memory.request(5)\n"), "request") == [5]
assert operands(compile_case("write", "        memory.write(5, 3)\n"), "write") == [5, 3]

# A state address is not a literal; the literal data still is.
assert operands(compile_case("state", "        memory.write(address, 3)\n"), "write") == [None, 3]

(build / "commands.json").write_text(json.dumps(commands, indent=2) + "\n")
print(f"memory literal address evidence: {build}")
