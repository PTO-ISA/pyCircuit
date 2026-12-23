"""Create a pyCircuit System for a copy stream between two autonomous Nodes."""

import argparse
import json
import shutil
import struct
from pathlib import Path

from system import CYCLES, render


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


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("workload", type=Path)
    parser.add_argument("directory", type=Path)
    args = parser.parse_args()
    try:
        src = Path(__file__).resolve().parents[1]
        writes = copy_writes(json.loads(args.workload.read_text()))
        kernel, bench = render((src / "kernel.py").read_text(), writes)
        out = args.directory
        out.mkdir(parents=True, exist_ok=True)
        marker = out / ".wse-pto-replay"
        if not marker.is_file() and any(out.iterdir()):
            raise ValueError("choose a fresh output directory for System sources")
        marker.touch()
        shutil.copyfile(src / "node.py", out / "node.py")
        (out / "kernel.py").write_text(kernel)
        (out / "bench.py").write_text(bench)
        (out / "CMakeLists.txt").write_text(
            f"""cmake_minimum_required(VERSION 3.25)
project(WseReplay LANGUAGES CXX)
find_package(pycircuit CONFIG REQUIRED COMPONENTS Runtime)
include("${{PYCIRCUIT_CMAKE_DIR}}/PycircuitExamples.cmake")
pycircuit_add_example(wse_replay
  PACKAGE wse
  TOP wse.bench.Replay
  ENTRY_SOURCE bench
  CYCLES {CYCLES}
  SOURCES kernel.py node.py bench.py)
"""
        )
    except (KeyError, OSError, ValueError, TypeError, OverflowError) as exc:
        parser.error(str(exc))


if __name__ == "__main__":
    main()
