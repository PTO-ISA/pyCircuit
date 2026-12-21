"""Compile a forward-wired bank of stateful children and rebind from disk."""

import argparse
import os
import re
import subprocess
import sys
from pathlib import Path

parser = argparse.ArgumentParser()
for option in ("repo", "source-compiler", "linker", "scratch"):
    parser.add_argument("--" + option, required=True)
args = parser.parse_args()
scratch = Path(args.scratch).resolve()
env = dict(
    os.environ,
    PYTHONPATH=str(Path(args.repo).resolve() / "python"),
    PYTHONDONTWRITEBYTECODE="1",
    PYCIRCUIT_SOURCE_COMPILER=args.source_compiler,
    PYCIRCUIT_LINKER=args.linker,
)


def compile_unit(name, source, error=None):
    folder = scratch / name
    folder.mkdir(parents=True)
    (folder / "bank.py").write_text(source)
    proc = subprocess.run(
        [
            sys.executable,
            "-m",
            "pycircuit.cli",
            "compile",
            "-c",
            "bank.py",
            "--source-root",
            folder,
            "-o",
            "unit",
        ],
        env=env,
        cwd=folder,
        capture_output=True,
        text=True,
        timeout=120,
    )
    diagnostics = proc.stdout + proc.stderr
    assert proc.returncode == (1 if error else 0), diagnostics
    if error:
        assert error in diagnostics and "Traceback" not in diagnostics, diagnostics
    return folder


def link(folder, output, *options):
    subprocess.run(
        [
            args.linker,
            "--body",
            "unit/bank.acir",
            "--header",
            "unit/bank.interface.acir",
            "--top",
            "bank.Top",
            *options,
            "--output",
            output,
        ],
        env=env,
        cwd=folder,
        check=True,
    )
    subprocess.run(
        [args.linker, "--verify-only", "--design", output],
        env=env,
        cwd=folder,
        check=True,
    )
    return (folder / output / "design.gfir.mlir").read_text()


for n in (2, 40):
    source = f"""import pycircuit as ac

@ac.module
def Accumulator(delta: ac.u8) -> ac.u8:
    total: ac.u8 = 0

    @ac.rule
    def update() -> None:
        total = total + delta

    return total

@ac.module
def Split(value: ac.u8) -> tuple[ac.u8, ac.u8]:
    return value + 1, value

@ac.module
def Top(requests: ac.table[{n}, ac.u8]) -> tuple[ac.u8, ac.u8, ac.u8, ac.u8]:
    data = ac.array[ac.u8]({n})
    echo = ac.array[ac.u8]({n})
    saved = ac.array[ac.u8]({n})
    for i in range({n}):
        saved[i] = Accumulator(data[i])
        data[i], echo[i] = Split(requests[i])
    return saved[0], saved[{n - 1}], echo[0], echo[{n - 1}]
"""
    work = compile_unit(str(n), source)
    ir = link(work, "linked", "--preserve-hierarchy")
    for child in ("Accumulator", "Split"):
        symbols = re.findall(rf"gfir\.instance @(\S+) of @bank\.{child}\b", ir)
        assert len(symbols) == len(set(symbols)) == n, (child, symbols)
    assert "ac.source_sites" in ir and 'kind = "iteration"' in ir, work
    assert "ac.static_loops" in ir and f"count = {n} " in ir, work
    assert '["index", ["name", "requests"], ["name", "i"]]' in ir, work
    plain, changed = re.subn(r"ac\.static_loops = \[.*\], domains = ", "domains = ", ir)
    assert changed == 1, work
    (work / "no-template.mlir").write_text(plain)
    assert "ac.static_loops" not in link(work, "default"), work


chain = compile_unit(
    "chain",
    """import pycircuit as ac
N = 3

@ac.module
def Add(value: ac.u8) -> ac.u8:
    return value + 1

@ac.module
def Top(value: ac.u8) -> ac.u8:
    data = ac.array[ac.u8](N)
    data[N - 1] = Add(value)
    for i in range(N - 1):
        data[i] = Add(data[i + 1])
    for j in range(0):
        unused = Add(value)
    return data[0]
""",
)
graph = link(chain, "linked", "--preserve-hierarchy")
assert graph.count(" of @bank.Add") == 3, chain


grid = compile_unit(
    "grid",
    """import pycircuit as ac

@ac.module
def Add(value: ac.u8) -> ac.u8:
    return value + 1

@ac.module
def Top(value: ac.u8) -> tuple[ac.u8, ac.u8]:
    data = ac.array[ac.u8](6)
    ready = ac.array[ac.u1](4)
    valid = ac.array[ac.u1](4)
    edges = ac.array[ac.u8](4)
    link_id = 0
    for row in range(2):
        for col in range(3):
            lane = row * 3 + col
            if lane % 3 < 2:
                data[lane] = Add(data[lane + 1])
                ready[link_id], valid[link_id], edges[link_id] = ac.queue[ac.u8](
                    value[link_id:link_id + 1], data[lane], value[0:1], depth=2
                )
                link_id = link_id + 1
            else:
                data[lane] = Add(value)
    return edges[0], edges[link_id - 1]
""",
)
grid_ir = link(grid, "linked", "--preserve-hierarchy")
assert grid_ir.count(" of @bank.Add") == 6, grid
assert grid_ir.count('kind = "iteration"') == 2 * (6 + 4), grid
assert 'index = "row"' in grid_ir and 'index = "col"' in grid_ir, grid


def invalid(name, body, reason):
    source = """import pycircuit as ac

@ac.module
def Top(value: ac.u8) -> ac.u8:
    data = ac.array[ac.u8](2)
    data[0] = value
"""
    compile_unit(name, source + body, reason)


invalid(
    "duplicate", "    data[0] = value\n    return data[0]\n", "duplicate ac.array binding"
)
invalid("bounds", "    return data[2]\n", "ac.array index out of range")
invalid("missing", "    return data[1]\n", "undriven ac.array element")
invalid("index", "    return data[value]\n", "requires a closed Integer")
invalid(
    "rebound",
    "    slot = 1\n    slot = value\n    return data[slot]\n",
    "requires a closed Integer",
)
invalid(
    "shadow",
    "    for value in range(1):\n        data[value + 1] = value\n    return data[1]\n",
    "shadows an existing binding",
)
invalid(
    "dynamic-branch",
    "    for i in range(1):\n        if value == 0:\n            data[i + 1] = value\n"
    "    return data[0]\n",
    "requires a closed Integer",
)
invalid(
    "partial",
    "    data[0][0:1] = value[0:1]\n    return data[0]\n",
    "bind a whole ac.array element",
)
invalid(
    "type",
    "    other = ac.array[ac.u1](1)\n    other[0] = value\n    return value\n",
    "changes the hardware type",
)
