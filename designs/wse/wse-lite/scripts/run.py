"""Run a WSE-Lite program on the 3×3 or 5×8 mesh."""

import argparse
import json
import subprocess
from itertools import zip_longest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
# One JSON object per model/isa.py Instruction.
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
    "BSP": (12, ("slot",)),
}
# Exclusive limits for the operands accepted by the JSON loader.
LIMITS = {
    "reg": 8,
    "imm": 1 << 128,
    "x": 3,
    "y": 3,
    "addr": 1 << 27,
    "length": 1025,
    "src": 1 << 27,
    "counter": 4,
    "spr": 4,
    "mask": 16,
    "target": 32,
    "latency": 256,
    "slot": 8,
}


def word(inst, size, limits):
    op = inst.get("op") if isinstance(inst, dict) else None
    if not isinstance(op, str) or op not in OPS:
        raise ValueError("expected an instruction with a known op")
    code, fields = OPS[op]
    if op in ("ADD", "MUL"):
        inst = {"latency": 1, **inst}
        fields = (*fields, "latency")
    if op == "WRITE_NOTIFY" and "src" in inst:
        fields = ("src", *fields[1:])
    if inst.keys() != {"op", *fields}:
        raise ValueError(f"{op} expects {', '.join(fields) or 'no operands'}")
    args = {}
    for name, limit in limits.items():
        value = inst.get(name, 0)
        if name == "imm" and isinstance(value, str):
            value = int(value, 0)
        if type(value) is not int or not 0 <= value < limit:
            raise ValueError(f"{name} must be in 0..{limit - 1}")
        args[name] = value
    if args["target"] >= size:
        raise ValueError("branch target outside this core's program")
    if inst.get("latency") == 0:
        raise ValueError("latency must be positive")
    if inst.get("mask") == 0:
        raise ValueError("WAIT_ANY needs a nonempty mask")
    if args["addr"] % 4 or args["src"] % 4:
        raise ValueError("addr and src must be 4-byte aligned")
    if op == "WRITE_NOTIFY":
        if not args["length"]:
            raise ValueError("WRITE_NOTIFY needs a nonempty Tile")
        if "reg" in inst and args["length"] > 16:
            raise ValueError("use src for Tiles larger than 16 bytes")

    # Match host.cpp readWord, splitting the 128-bit immediate low word first.
    hi, lo = divmod(args["imm"], 1 << 64)
    return (
        f"{code} {args['reg']} {lo} {hi} {args['x']} {args['y']} {args['addr']} {args['length']} "
        f"{args['counter']} {args['spr']} {args['mask']} {args['target']} {args['latency']}"
        f" {int('src' in inst)} {args['src']} {args['slot']}"
    )


# ndf: implements=WSE-SPEC-004
def program(core, instructions, pair, limits, groups):
    if not isinstance(instructions, list) or not 1 <= len(instructions) <= 32:
        raise ValueError(f"core {core} needs 1..32 instructions")
    if instructions[-1] != {"op": "HALT"}:
        raise ValueError(f"core {core} must end in HALT")
    for pc, inst in enumerate(instructions):
        try:
            if pair and isinstance(inst, dict) and inst.get("op") == "WRITE_NOTIFY":
                if "x" in inst or "y" in inst:
                    raise ValueError("use a mesh program for explicit destinations")
                inst = {**inst, "x": 1 - core, "y": 0}
            encoded = word(inst, len(instructions), limits)
            if inst["op"] == "BSP" and not (groups & (1 << inst["slot"])):
                raise ValueError("core is not a member of the requested BSP slot")
            yield encoded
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


def bsp_memberships(config, nodes, count):
    """Translate logical program IDs into one slot mask per physical node."""
    if not isinstance(config, dict):
        raise ValueError("expected a bsp_groups object")
    masks = [0] * count
    slots = {str(i) for i in range(LIMITS["slot"])}
    for key, members in config.items():
        if key not in slots:
            raise ValueError("BSP slot must be 0..7")
        if not isinstance(members, list) or not members:
            raise ValueError(f"BSP slot {key} requires a nonempty list of cores")
        bit = 1 << int(key)
        for core in members:
            if type(core) is not int or not 0 <= core < len(nodes):
                raise ValueError(f"invalid core in BSP slot {key}")
            node = nodes[core]
            if masks[node] & bit:
                raise ValueError(f"duplicate core {core} in BSP slot {key}")
            masks[node] |= bit
    return masks


# ndf: implements=WSE-SPEC-006
def run(path, sim, limit):
    doc = json.loads(path.read_text())
    if not isinstance(doc, dict) or doc.keys() - {"cores", "bsp_groups"}:
        raise ValueError("expected cores and optional bsp_groups")
    cores = doc.get("cores")
    # Older 2×2 programs occupy the upper-left square, preserving coordinates.
    if (
        not isinstance(cores, dict)
        or len(cores) not in (2, 4, 9, 40)
        or set(cores) != {str(i) for i in range(len(cores))}
    ):
        raise ValueError("supply cores 0..39, 0..8, 0..3 or 0..1")
    large = len(cores) == 40
    if sim is None:
        mesh = "mesh_5x8" if large else "mesh_3x3"
        sim = ROOT / ".pycircuit_out" / mesh / "wse-mesh"
    if limit is None:
        limit = 60000 if large else 10000
    nodes = (0, 1, 3, 4) if len(cores) == 4 else range(len(cores))
    if not 1 <= limit < 1 << 32:
        raise ValueError("invalid cycle limit")
    limits = dict(LIMITS, x=8, y=5) if large else LIMITS
    halt = word({"op": "HALT"}, 1, limits)
    streams = [()] * (40 if large else 9)
    groups = bsp_memberships(doc.get("bsp_groups", {}), nodes, len(streams))
    for core, node in enumerate(nodes):
        streams[node] = program(
            core, cores[str(core)], len(cores) == 2, limits, groups[node]
        )
    rows = list(zip_longest(*streams, fillvalue=halt))
    data = f"{len(rows)} {limit}\n" + " ".join(map(str, groups)) + "\n"
    data += "".join(" ".join(row) + "\n" for row in rows)
    result = subprocess.run([sim], input=data, text=True, stdout=subprocess.PIPE)
    if result.returncode:
        raise SystemExit(1)
    cycles, *states = result.stdout.splitlines()
    return {
        "load_cycles": len(rows),
        "execution_cycles": int(cycles),
        "cores": {str(i): state(states[n]) for i, n in enumerate(nodes)},
    }


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("program", type=Path)
    parser.add_argument("--sim", type=Path)
    parser.add_argument("--max-cycles", type=int)
    options = parser.parse_args()
    try:
        result = run(options.program, options.sim, options.max_cycles)
        print(json.dumps(result, indent=2))
    except (ValueError, OSError) as error:
        parser.error(str(error))
