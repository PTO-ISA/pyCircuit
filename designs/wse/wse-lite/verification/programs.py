"""Check independent results from explicit programs on one prebuilt WSE pair."""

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
            [sys.executable, "driver/run.py", str(path), "--max-cycles", "40"],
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
    # FIFO stages delay first SHA write to cycle 3; Tile commits end at 6/10.
    # WAIT commits at 11, reads span 12..27, HALT is observed at 28 (29 ticks).
    assert (result["load_cycles"], result["execution_cycles"]) == (12, 29), result


# ndf: verifies=WSE-VER-002,WSE-VER-003
def verify_programs():
    example = ROOT / "examples/copy.json"
    values = [1, -2.5, 3.25, 4, 5, 6, 7, -8]
    check_copy(run(example), values)

    reverse = json.loads(example.read_text())
    cores = reverse["cores"]
    cores["0"], cores["1"] = cores["1"], cores["0"]
    cores["0"][2] = {"op": "WAIT_ANY", "reg": 7, "mask": 8}
    cores["1"][0]["imm"] = "0x4080000040500000c0200000c1100000"
    check_copy(run(reverse), [-9, *values[1:]], sender=1)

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
    print("PASS: copy, reverse WAIT_ANY, arithmetic/control, and WAIT timeout")


if __name__ == "__main__":
    verify_programs()
