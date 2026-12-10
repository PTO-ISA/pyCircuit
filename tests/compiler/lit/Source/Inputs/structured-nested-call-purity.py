"""A call nested in an expression of a structured ordered body keeps the purity contract.

A Method, queue or memory call stays legal where a statement may call one,
and is refused at the call inside a branch test or a conditional
expression, with a constant test or not. An explicit if/else lowers its two
calls into the two regions of one ac.source.if.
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
build = Path(tempfile.mkdtemp(prefix="nested-call-purity-", dir=scratch))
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
def Picker():
    left = ac.queue[ac.u8](depth=2, latency=1)
    right = ac.queue[ac.u8](depth=2, latency=1)
    out = ac.queue[ac.u8](depth=4, latency=1)
    bias: ac.u8 = 0
    choose_left: ac.u1 = 0

    @ac.method
    def put_left(value: ac.u8) -> None:
        left.push(value)

    @ac.method
    def put_right(value: ac.u8) -> None:
        right.push(value)

    @ac.method
    def set_mode(mode: ac.u1) -> None:
        choose_left = mode

    @ac.method
    def take() -> ac.u8:
        return out.pop()

    @ac.rule
    def pick() -> None:
"""
REFUSED = "Method calls are forbidden in branch tests and conditional expressions"


def compile_case(name, body, accepted):
    folder = build / name
    folder.mkdir()
    (folder / "picker.py").write_text(MODULE + body)
    result = subprocess.run(
        [
            sys.executable,
            "-m",
            "pycircuit.cli",
            "compile",
            "-c",
            "picker.py",
            "--source-root",
            str(folder),
            "--package-prefix",
            f"purity_{name}",
            "-o",
            str(folder / "acir"),
        ],
        cwd=folder,
        env=env,
        text=True,
        capture_output=True,
        timeout=600,
    )
    text = result.stdout + result.stderr
    commands.append({"case": name, "exit_status": result.returncode, "text": text})
    assert result.returncode == (0 if accepted else 1), commands[-1]
    assert "Traceback" not in result.stderr, commands[-1]
    return text, folder / "acir"


def refused_at(name, body, column):
    text, _ = compile_case(name, body, accepted=False)
    assert REFUSED in text, commands[-1]
    # The diagnostic sits on the call (line 30), not on the transported unit.
    assert f'loc("picker.py":30:{column}): error: {REFUSED}' in text, commands[-1]


def pick_rule(units):
    text = units.joinpath("picker.acir").read_text()
    rule = re.search(r"(?m)^([ \t]*)ac\.source\.rule @pick\b[\s\S]*?^\1\}", text)
    assert rule, text
    return rule[0]


# A call nested in an argument is a call of the body.
_, units = compile_case("argument", "        out.push(left.pop())\n", accepted=True)
rule = pick_rule(units)
pops = re.findall(r'(%\w+) = ac\.source\.call %\w+\["pop"\]\(\)', rule)
pushes = re.findall(r'ac\.source\.call %\w+\["push"\]\((%\w+)\)', rule)
assert len(pops) == 1 and pushes == pops, rule

# Both arms of a conditional expression, with a state test and a constant one.
refused_at(
    "conditional",
    "        x = left.pop() if choose_left == 1 else right.pop()\n"
    "        out.push(x)\n",
    column=13,
)
refused_at(
    "constant",
    "        x = left.pop() if bias == 0 else right.pop()\n        out.push(x)\n",
    column=13,
)

# The test of a branch statement is a pure expression too.
refused_at(
    "test",
    "        if left.pop() == 1:\n            out.push(1)\n"
    "        else:\n            out.push(2)\n",
    column=12,
)

# The statement form keeps one call in each region of the branch.
_, units = compile_case(
    "statement",
    "        if choose_left == 1:\n            x = left.pop()\n"
    "        else:\n            x = right.pop()\n        out.push(x)\n",
    accepted=True,
)
branch = pick_rule(units)
branch = branch[branch.index("ac.source.if") :]
then_text, rest = branch.split("} else {", 1)
else_text = rest[: rest.index("}\n")]
call = re.compile(r'ac\.source\.call (%\S+)\["pop"\]')
then_pop, else_pop = call.findall(then_text), call.findall(else_text)
assert len(then_pop) == 1 and len(else_pop) == 1, commands[-1]
assert then_pop != else_pop, commands[-1]

(build / "commands.json").write_text(json.dumps(commands, indent=2) + "\n")
print(f"nested call purity evidence: {build}")
