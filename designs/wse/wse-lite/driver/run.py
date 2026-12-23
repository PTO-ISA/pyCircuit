"""Load two explicit instruction streams into one prebuilt WSE-Lite Pair."""

import argparse
import json
import subprocess
from itertools import zip_longest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
# One JSON object per kernel.py Instruction. Only ADD/MUL have an optional latency.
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
    "WRITE_NOTIFY": (9, ("reg", "addr", "length", "counter")),
    "BNE": (10, ("reg", "imm", "target")),
    "JMP": (11, ("target",)),
}
WIDTHS = {
    "reg": 3,
    "imm": 128,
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
        f"{code} {args['reg']} {lo} {hi} {args['addr']} {args['length']} "
        f"{args['counter']} {args['spr']} {args['mask']} {args['target']} {args['latency']}"
    )


# ndf: implements=WSE-SPEC-004
def program(core, instructions):
    if not isinstance(instructions, list) or not 1 <= len(instructions) <= 32:
        raise ValueError(f"core {core} needs 1..32 instructions")
    if instructions[-1] != {"op": "HALT"}:
        raise ValueError(f"core {core} must end in HALT")
    for pc, inst in enumerate(instructions):
        try:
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
    if not isinstance(cores, dict) or cores.keys() != {"0", "1"}:
        raise ValueError("supply both core 0 and core 1")
    if not 1 <= limit < 1 << 32:
        raise ValueError("invalid cycle limit")
    a = program(0, cores["0"])
    b = program(1, cores["1"])
    rows = list(zip_longest(a, b, fillvalue=word({"op": "HALT"}, 1)))
    data = f"{len(rows)} {limit}\n" + "".join(f"{x} {y}\n" for x, y in rows)
    result = subprocess.run([sim], input=data, text=True, stdout=subprocess.PIPE)
    if result.returncode:
        raise SystemExit(1)
    cycles, first, second = result.stdout.splitlines()
    return {
        "load_cycles": len(rows),
        "execution_cycles": int(cycles),
        "cores": {"0": state(first), "1": state(second)},
    }


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("program", type=Path)
    parser.add_argument(
        "--sim", type=Path, default=ROOT / ".pycircuit_out/driver/wse-pair"
    )
    parser.add_argument("--max-cycles", type=int, default=10000)
    options = parser.parse_args()
    try:
        result = run(options.program, options.sim, options.max_cycles)
        print(json.dumps(result, indent=2))
    except (ValueError, OSError) as error:
        parser.error(str(error))
