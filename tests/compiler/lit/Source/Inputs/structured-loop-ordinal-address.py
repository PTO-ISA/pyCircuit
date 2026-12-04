"""A loop ordinal used as a memory address compiles to round-trippable Source ACIR.

A structured loop without carried values ends its body with
`ac.source.step() : ()`; the step's assembly accepts the empty carried-type list,
so the published unit passes native verification instead of failing to parse.
"""

from __future__ import annotations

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
build = Path(tempfile.mkdtemp(prefix="loop-ordinal-address-", dir=scratch))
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
    memory = ac.sync_mem[ac.u8](depth=4)

    @ac.rule
    def looped() -> None:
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
            f"loop_{name}",
            "-o",
            str(folder / "acir"),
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
    text = (folder / "acir" / "store.acir").read_text()
    return text[text.index("ac.source.rule @looped") :]


# The loop carries nothing: the ordinal alone addresses the memory.
rule = compile_case(
    "ordinal_address", "        for i in range(2):\n            memory.write(i, 1)\n"
)
assert "ac.source.loop range 2" in rule, rule
assert "ac.source.ordinal" in rule, rule
assert "ac.source.step() : ()" in rule, rule

(build / "commands.json").write_text(json.dumps(commands, indent=2) + "\n")
print(f"loop ordinal address evidence: {build}")
