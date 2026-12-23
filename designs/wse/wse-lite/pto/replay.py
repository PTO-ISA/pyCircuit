"""Load a WSE copy workload into the compiled pair and report observed state."""

import argparse
import json
import struct
import subprocess
from itertools import zip_longest
from pathlib import Path

# Numeric encoding of the Instruction subset in kernel.py.
HALT, MOV, LOAD, SUBSCRIBE, WAIT, WRITE_NOTIFY = 0, 1, 4, 6, 7, 9


def key(operand):
    return operand["id"], operand["version"]


# ndf: implements=WSE-SPEC-005
def copy_writes(program):
    if len(program["pes"]) != 1:
        raise ValueError("the producer requires one PE")
    pe = program["pes"][0]
    if (pe["core_id"], pe["pe_id"]) != (0, 0):
        raise ValueError("the copy producer is core 0, PE 0")
    loaded = {}
    written = set()
    writes = []
    for op in pe["instructions"]:
        if op["op"] not in ("TLOAD", "TSTORE"):
            raise ValueError(f"{op['op']} requires a compute or communication model")
        addr = op["addr"]
        size = op["bytes"]
        if (
            type(size) is not int
            or size not in (4, 8, 12, 16)
            or op["dtype"] != "fp32"
            or op["stride"] != 4 * op["shape"][1]
        ):
            raise ValueError(
                "the Node requires a contiguous FP32 Tile of at most 16 bytes"
            )
        if op["op"] == "TLOAD":
            # Preserve FP32 bits. Only the test producer supplies source data.
            payload = b"".join(struct.pack("<f", x) for x in op["data"])
            if len(payload) != size:
                raise ValueError("inconsistent input size")
            loaded[key(op["outputs"][0])] = list(
                struct.unpack(f"<{size // 4}I", payload)
            )
        else:
            if type(addr) is not int or addr % 4 or not 0 <= addr <= 524288 - size:
                raise ValueError("invalid destination SRAM address")
            span = range(addr, addr + size, 4)
            if written.intersection(span):
                raise ValueError("copy replay requires disjoint destinations")
            binding = op["notify"]
            words = loaded[key(op["inputs"][0])]
            if len(words) * 4 != size:
                raise ValueError("copy operands must have matching size")
            for name in ("counter", "spr"):
                if type(binding[name]) is not int or not 0 <= binding[name] < 4:
                    raise ValueError(f"invalid {name}")
            writes.append(
                {
                    "dst": addr,
                    "words": words,
                    "counter": binding["counter"],
                    "spr": binding["spr"],
                }
            )
            written.update(span)
    return writes


def instruction(op, reg=0, imm=0, addr=0, length=0, counter=0, spr=0):
    """One typed instruction on the host's input stream, low word first."""
    return f"{op} {reg} {imm & ((1 << 64) - 1)} {imm >> 64} {addr} {length} {counter} {spr}"


# ndf: implements=WSE-SPEC-006
def run(writes, sim):
    sender, receiver = [], []
    counts = [0] * 4
    reads = {}
    for item in writes:
        dst, words = item["dst"], item["words"]
        counter, spr = item["counter"], item["spr"]
        data = sum(x << (32 * i) for i, x in enumerate(words))
        sender.append(instruction(MOV, imm=data))
        sender.append(
            instruction(WRITE_NOTIFY, addr=dst, length=len(words) * 4, counter=counter)
        )
        counts[counter] += 1
        receiver.append(instruction(MOV, imm=counts[counter]))
        receiver.append(instruction(SUBSCRIBE, counter=counter, spr=spr))
        receiver.append(instruction(WAIT, spr=spr))
        for i in range(len(words)):
            receiver.append(instruction(LOAD, reg=i + 1, addr=dst + 4 * i))
        # At this PC the synchronous LOADs have committed, before reuse of R1..R4.
        reads[len(receiver)] = (dst, len(words))

    if not reads or max(len(sender), len(receiver)) >= 32:
        raise ValueError(
            "expected a non-empty program with space for HALT at a five-bit PC"
        )
    load_cycles = 1 + max(len(sender), len(receiver))
    rows = [str(load_cycles)]
    halt = instruction(HALT)
    for a, b in zip_longest(sender + [halt], receiver + [halt], fillvalue=halt):
        rows.append(f"{a} {b}")
    result = subprocess.run(
        [sim],
        input="\n".join(rows) + "\n",
        text=True,
        stdout=subprocess.PIPE,
        check=True,
    )
    words = []
    samples = result.stdout.splitlines()
    if not samples:
        raise ValueError("no state received from the simulator")
    for row in samples:
        pa, pb, *values = map(int, row.split())
        source_counts, dest_counts, registers = values[:4], values[4:8], values[8:]
        if pb in reads:
            dst, size = reads.pop(pb)
            for i in range(size):
                words.append({"addr": dst + 4 * i, "value": registers[i]})
    if (pa, pb) != (len(sender), len(receiver)):
        raise ValueError("unexpected HALT address")
    if reads or any(source_counts) or dest_counts != counts:
        raise ValueError("incomplete readback or unexpected notification counts")
    return {
        "load_cycles": load_cycles,
        "cycles": len(samples) - 1,
        "pcs": [pa, pb],
        "counts": [source_counts, dest_counts],
        "words": words,
    }


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("workload", type=Path)
    parser.add_argument(
        "--sim",
        type=Path,
        default=Path(__file__).resolve().parents[1]
        / ".pycircuit_out/pto/node/wse-pair",
    )
    args = parser.parse_args()
    try:
        writes = copy_writes(json.loads(args.workload.read_text()))
        print(json.dumps(run(writes, args.sim.resolve()), indent=2))
    except (
        KeyError,
        IndexError,
        OSError,
        ValueError,
        TypeError,
        OverflowError,
        subprocess.CalledProcessError,
    ) as exc:
        parser.error(str(exc))


if __name__ == "__main__":
    main()
