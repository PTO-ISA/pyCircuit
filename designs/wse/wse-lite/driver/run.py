"""Load a 2×2 mesh or a legacy two-core program into one WSE-Lite simulator."""

import argparse
import json
import subprocess
from itertools import zip_longest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
# One JSON object per kernel.py Instruction.
OPS = {
    "HALT": (0, ()),
    "MOV": (1, ("reg", "imm")),
    "ADD": (2, ("reg", "imm")),
    "MUL": (3, ("reg", "imm")),
    "LOAD": (4, ("reg", "addr")),
    "STORE": (5, ("reg", "addr")),
    "SUBSCRIBE": (6, ("counter", "reg", "spr")),
    "WAIT": (7, ("spr",)),
    "WAIT_ANY": (8, ("mask", "reg")),
    "WRITE_NOTIFY": (9, ("reg", "x", "y", "addr", "length", "counter")),
    "BNE": (10, ("reg", "imm", "target")),
    "JMP": (11, ("target",)),
}
WIDTHS = {
    "reg": 3,
    "imm": 128,
    "x": 1,
    "y": 1,
    "addr": 19,
    "length": 5,
    "counter": 2,
    "spr": 2,
    "mask": 4,
    "target": 5,
    "latency": 8,
}


def word(inst, size):
    op = inst.get("op") if isinstance(inst, dict) else None
    if not isinstance(op, str) or op not in OPS:
        raise ValueError("expected an instruction with a known op")
    code, fields = OPS[op]
    if op in ("ADD", "MUL"):
        inst = {"latency": 1, **inst}
        fields = (*fields, "latency")
    if inst.keys() != {"op", *fields}:
        raise ValueError(f"{op} expects {', '.join(fields) or 'no operands'}")
    args = {}
    for name, bits in WIDTHS.items():
        value = inst.get(name, 0)
        if name == "imm" and isinstance(value, str):
            value = int(value, 0)
        if type(value) is not int or not 0 <= value < 1 << bits:
            raise ValueError(f"{name} must fit u{bits}")
        args[name] = value
    if args["target"] >= size:
        raise ValueError("branch target outside this core's program")
    if inst.get("latency") == 0:
        raise ValueError("latency must be positive")
    if inst.get("mask") == 0:
        raise ValueError("WAIT_ANY needs a nonempty mask")
    if args["addr"] % 4 or args["addr"] + args["length"] > 512 * 1024:
        raise ValueError("expected an aligned address within SRAM")
    if op == "WRITE_NOTIFY" and not 1 <= args["length"] <= 16:
        raise ValueError("WRITE_NOTIFY length must be 1..16 bytes")

    # Match host.cpp readWord, splitting the 128-bit immediate low word first.
    hi, lo = divmod(args["imm"], 1 << 64)
    return (
        f"{code} {args['reg']} {lo} {hi} {args['x']} {args['y']} {args['addr']} {args['length']} "
        f"{args['counter']} {args['spr']} {args['mask']} {args['target']} {args['latency']}"
    )


# ndf: implements=WSE-SPEC-004
def program(core, instructions, pair):
    if not isinstance(instructions, list) or not 1 <= len(instructions) <= 32:
        raise ValueError(f"core {core} needs 1..32 instructions")
    if instructions[-1] != {"op": "HALT"}:
        raise ValueError(f"core {core} must end in HALT")
    for pc, inst in enumerate(instructions):
        try:
            if pair and isinstance(inst, dict) and inst.get("op") == "WRITE_NOTIFY":
                if "x" in inst or "y" in inst:
                    raise ValueError("use four cores for explicit destinations")
                inst = {**inst, "x": 1 - core, "y": 0}
            yield word(inst, len(instructions))
        except ValueError as exc:
            raise ValueError(f"core {core} PC {pc}: {exc}") from exc


# ndf: implements=WSE-SPEC-005
def state(line):
    pc, halted, *values = map(int, line.split())
    words = zip(values[4::2], values[5::2], strict=True)
    return {
        "pc": pc,
        "halted": bool(halted),
        "counts": values[:4],
        "regs": [lo | (hi << 64) for lo, hi in words],
    }


# ndf: implements=WSE-SPEC-006
def run(path, sim, limit):
    doc = json.loads(path.read_text())
    if not isinstance(doc, dict) or doc.keys() != {"cores"}:
        raise ValueError("expected a cores object")
    cores = doc["cores"]
    if not isinstance(cores, dict) or cores.keys() not in (
        {"0", "1"},
        {"0", "1", "2", "3"},
    ):
        raise ValueError("supply cores 0..3 or a legacy pair 0..1")
    if not 1 <= limit < 1 << 32:
        raise ValueError("invalid cycle limit")
    streams = [
        program(i, cores.get(str(i), [{"op": "HALT"}]), len(cores) == 2)
        for i in range(4)
    ]
    rows = list(zip_longest(*streams, fillvalue=word({"op": "HALT"}, 1)))
    data = f"{len(rows)} {limit}\n" + "".join(" ".join(row) + "\n" for row in rows)
    result = subprocess.run([sim], input=data, text=True, stdout=subprocess.PIPE)
    if result.returncode:
        raise SystemExit(1)
    cycles, *states = result.stdout.splitlines()
    return {
        "load_cycles": len(rows),
        "execution_cycles": int(cycles),
        "cores": {key: state(states[int(key)]) for key in cores},
    }


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("program", type=Path)
    parser.add_argument(
        "--sim", type=Path, default=ROOT / ".pycircuit_out/driver/wse-mesh"
    )
    parser.add_argument("--max-cycles", type=int, default=10000)
    options = parser.parse_args()
    try:
        result = run(options.program, options.sim, options.max_cycles)
        print(json.dumps(result, indent=2))
    except (ValueError, OSError) as error:
        parser.error(str(error))
