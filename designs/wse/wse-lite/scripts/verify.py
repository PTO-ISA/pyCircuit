"""Check independent results from explicit programs on one prebuilt 3×3 WSE mesh."""

import json
import struct
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]


def run(program, *, timeout=False):
    with tempfile.TemporaryDirectory(prefix="wse-program-") as directory:
        if isinstance(program, Path):
            path = program
        else:
            path = Path(directory) / "program.json"
            path.write_text(json.dumps(program), encoding="utf-8")
        result = subprocess.run(
            [sys.executable, "scripts/run.py", str(path), "--max-cycles", "160"],
            cwd=ROOT,
            capture_output=True,
            text=True,
            timeout=60,
        )
    if timeout:
        assert result.returncode != 0, "unreachable WAIT unexpectedly halted"
        assert "timeout" in result.stderr.lower(), result.stderr
        return None
    assert result.returncode == 0, result.stdout + result.stderr
    return json.loads(result.stdout)


def check_core(result, core, pc, regs, counts):
    state = result["cores"][str(core)]
    assert state["halted"] is True, state
    assert state["pc"] == pc and state["counts"] == counts, state
    assert state["regs"] == regs, state


def check_copy(result, values, sender=0):
    words = list(struct.unpack("<8I", struct.pack("<8f", *values)))
    tail = int.from_bytes(struct.pack("<4f", *values[4:]), "little")
    check_core(result, sender, 4, [tail] + [0] * 7, [0] * 4)
    check_core(result, 1 - sender, 11, words, [0, 2, 0, 0])
    # Inject at 5 and 10. West input runs at 9 and 14, east one cycle earlier.
    assert (result["load_cycles"], result["execution_cycles"]) == (
        12,
        34 - sender,
    ), result


def send_tile(index, counter):
    return {
        "op": "WRITE_NOTIFY",
        "x": 1,
        "y": 1,
        "reg": 0,
        "addr": index * 16,
        "length": 16,
        "counter": counter,
    }


def receive_tiles(count, counter):
    return [
        {"op": "MOV", "reg": 0, "imm": count},
        {"op": "SUBSCRIBE", "counter": counter, "reg": 0, "spr": 0},
        {"op": "WAIT", "spr": 0},
        *({"op": "LOAD", "reg": i, "addr": i * 16} for i in range(count)),
        {"op": "HALT"},
    ]


# ndf: verifies=WSE-VER-004
def verify_mesh():
    program = json.loads((ROOT / "workloads/mesh.json").read_text())
    # The final 65 bytes arrive at node 8 on cycle 106. Crossing the row
    # boundary requires two writes at 107 and 108. WAIT follows at 109.
    for shift, cycles in ((0, 127), (4, 126)):
        # Move the 65-byte destination and its STORE/LOADs together.
        for core in ("0", "8"):
            for inst in program["cores"][core]:
                if 2044 <= inst.get("addr", 0) <= 2108:
                    inst["addr"] += shift
        result = run(program)
        check_core(result, 0, 11, [33] + [0] * 7, [0] * 4)
        check_core(result, 3, 6, [8] + [0] * 7, [0] * 4)
        check_core(result, 6, 2, [99] + [0] * 7, [0] * 4)
        check_core(result, 8, 13, [0xAABBCC44, 42, 99, 33, 42, 22, 7, 8], [0, 5, 0, 0])
        for idle in (1, 2, 4, 5, 7):
            check_core(result, idle, 0, [0] * 8, [0] * 4)
        assert (result["load_cycles"], result["execution_cycles"]) == (14, cycles)

    # All four neighbors inject at once. Each input of the center must progress.
    cores = {str(i): [{"op": "HALT"}] for i in range(9)}
    for i, sender in enumerate((1, 7, 5, 3)):
        cores[str(sender)] = [
            {"op": "MOV", "reg": 0, "imm": sender},
            send_tile(i, 0),
            {"op": "HALT"},
        ]
    cores["4"] = receive_tiles(4, 0)
    result = run({"cores": cores})
    check_core(result, 4, 7, [1, 7, 5, 3] + [0] * 4, [4, 0, 0, 0])

    # The legacy 2×2 input maps to nodes 0, 1, 3, 4. Both streams use 1 → 4.
    cores = {"2": [{"op": "HALT"}]}
    for sender in (0, 1):
        code = []
        for i in range(4 * sender, 4 * sender + 4):
            code.append({"op": "MOV", "reg": 0, "imm": i + 1})
            code.append(send_tile(i, 2))
        cores[str(sender)] = [*code, {"op": "HALT"}]
    cores["3"] = receive_tiles(8, 2)
    result = run({"cores": cores})
    check_core(result, 3, 11, list(range(1, 9)), [0, 0, 8, 0])
    check_core(result, 1, 8, [8] + [0] * 7, [0] * 4)


# ndf: verifies=WSE-VER-002,WSE-VER-003
def verify_programs():
    example = ROOT / "workloads/copy.json"
    values = [1, -2.5, 3.25, 4, 5, 6, 7, -8]
    check_copy(run(example), values)

    reverse = json.loads(example.read_text())
    cores = reverse["cores"]
    cores["0"], cores["1"] = cores["1"], cores["0"]
    cores["0"][2] = {"op": "WAIT_ANY", "reg": 7, "mask": 8}
    cores["1"][0]["imm"] = "0x4080000040500000c0200000c1100000"
    check_copy(run(reverse), [-9, *values[1:]], sender=1)

    # Subscribe on the first Tile's writeback (cycle 10), then reuse SPR3.
    # Both late subscriptions are due. The second Tile must not notify again.
    pending = json.loads(example.read_text())
    pending["cores"]["1"] = [
        {"op": "ADD", "reg": 0, "imm": 1, "latency": 10},
        {"op": "SUBSCRIBE", "counter": 1, "reg": 0, "spr": 3},
        {"op": "WAIT", "spr": 3},
        {"op": "SUBSCRIBE", "counter": 1, "reg": 0, "spr": 3},
        {"op": "SUBSCRIBE", "counter": 1, "reg": 0, "spr": 1},
        {"op": "WAIT_ANY", "mask": 10, "reg": 1},
        {"op": "WAIT_ANY", "mask": 10, "reg": 2},
        {"op": "HALT"},
    ]
    assert run(pending)["cores"]["1"]["regs"][1:3] == [1, 3]
    pending["cores"]["1"].insert(-1, {"op": "WAIT_ANY", "mask": 10, "reg": 3})
    run(pending, timeout=True)

    # Cycle 15 consumes SPR3 while the second Tile notifies SPR1.
    # The new event must remain available to the next instruction.
    overlap = json.loads(example.read_text())
    overlap["cores"]["0"][3]["counter"] = 2
    overlap["cores"]["1"] = [
        {"op": "MOV", "reg": 0, "imm": 1},
        {"op": "SUBSCRIBE", "counter": 1, "reg": 0, "spr": 3},
        {"op": "SUBSCRIBE", "counter": 2, "reg": 0, "spr": 1},
        {"op": "ADD", "reg": 0, "imm": 1, "latency": 12},
        {"op": "WAIT_ANY", "mask": 10, "reg": 1},
        {"op": "WAIT_ANY", "mask": 10, "reg": 2},
        {"op": "HALT"},
    ]
    assert run(overlap)["cores"]["1"]["regs"][1:3] == [3, 1]

    arithmetic = [
        {"op": "MOV", "reg": 0, "imm": 0},
        {"op": "MOV", "reg": 1, "imm": 0},
        {"op": "ADD", "reg": 0, "imm": 7, "latency": 1},
        {"op": "ADD", "reg": 1, "imm": 1},
        {"op": "BNE", "reg": 1, "imm": 3, "target": 2},
        {"op": "MUL", "reg": 0, "imm": 5, "latency": 2},
        {"op": "JMP", "target": 8},
        {"op": "MOV", "reg": 0, "imm": 999},
        {"op": "STORE", "reg": 0, "addr": 128},
        {"op": "LOAD", "reg": 2, "addr": 128},
        {"op": "HALT"},
    ]
    cycles = []
    for latency in (1, 4):
        arithmetic[2]["latency"] = latency
        result = run({"cores": {"0": arithmetic, "1": [{"op": "HALT"}]}})
        check_core(result, 0, 10, [105, 3, 105] + [0] * 5, [0] * 4)
        check_core(result, 1, 0, [0] * 8, [0] * 4)
        cycles.append(result["execution_cycles"])
    assert cycles[1] - cycles[0] == 9, cycles  # Three iterations, three extra cycles.

    unreachable = json.loads(example.read_text())
    unreachable["cores"]["1"][0]["imm"] = 3
    run(unreachable, timeout=True)
    verify_mesh()
    print(
        "PASS: copy, reverse WAIT_ANY, SPR reuse and consumption, arithmetic/control, WAIT timeout, four hops, center contention, shared link and variable-length SRAM transfers"
    )


if __name__ == "__main__":
    verify_programs()
