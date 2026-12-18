"""Read a PGAS workload or a native PyPTO chip swimlane capture."""

import argparse
import json
import subprocess
from pathlib import Path


def unsigned(value, limit=2**32 - 1):
    if type(value) is not int or not 0 <= value <= limit:
        raise ValueError(f"expected integer in [0,{limit}], got {value!r}")
    return value


def lane(record):
    return unsigned(record["core_id"], 39) * 4 + unsigned(record["pe_id"], 3)


def sync_offset(offset):
    if unsigned(offset, 512 * 1024 - 4) % 4:
        raise ValueError("unaligned Sync SRAM word")
    return offset


def request_id(record):
    return unsigned(record.get("request_id", record.get("event")), 2**64 - 1)


def transfer(r, put):
    if "src_gm_domain_id" in r:
        raise ValueError("GM DMA is outside the Core-to-Core PGAS model")
    core = r["core_id"]
    src = unsigned(r.get("src_core", core), 39)
    dst = unsigned(r.get("dst_core", core), 39)
    if src == dst or (src if put else dst) != core:
        raise ValueError("DMA endpoints must be local and remote")
    rows, size = unsigned(r["rows"]), unsigned(r["row_bytes"])
    if not rows or not size:
        raise ValueError("empty DMA transfer")
    geometry = []
    for side in ("src", "dst"):
        offset = unsigned(r[f"{side}_offset"])
        stride = unsigned(r.get(f"{side}_stride_bytes", size))
        if rows > 1 and side == "dst" and stride < size:
            raise ValueError("overlapping destination rows")
        if offset + (rows - 1) * stride + size > 2**32:
            raise ValueError("DMA crosses the 32-bit byte address space")
        geometry.extend((offset, stride))
    if ("notify_offset" in r) != ("notify_value" in r):
        raise ValueError("notification needs both offset and value")
    notify = sync_offset(r["notify_offset"]) if "notify_offset" in r else -1
    slot = unsigned(r["slot"], 7) if "slot" in r else -1
    if slot >= 0 and slot // 2 != r["pe_id"]:
        raise ValueError("DMA slot belongs to a different PE")
    return (
        request_id(r),
        slot,
        dst if put else src,
        rows,
        size,
        *geometry,
        notify,
        unsigned(r.get("notify_value", 0)),
    )


def instructions(data):
    # The capture describes traffic only. Do not replay CPU timings or infer
    # waits from the order in which the host happened to complete requests.
    if "dma_records" in data:
        if "pes" in data:
            raise ValueError("choose either pes or dma_records")
        for r in data["dma_records"]:
            if r["phase"] == "submit":
                yield lane(r), "DMA_GET", *transfer(r, False)
        return
    for group in data.get("groups", []):
        yield "GROUP", unsigned(group["id"], 7), *map(lane, group["members"])
    streams = [data] if "instructions" in data else data["pes"]
    for pe in streams:
        index = lane(pe)
        for r in pe["instructions"]:
            op = r["op"]
            if op in ("DMA_GET", "DMA_PUT"):
                descriptor = {**pe, **r}
                if lane(descriptor) != index:
                    raise ValueError("instruction does not belong to this PE")
                args = transfer(descriptor, op == "DMA_PUT")
            elif op in ("WAIT_EVENT", "RELEASE_EVENT"):
                args = (request_id(r),)
            elif op in ("SIGNAL", "WAIT_FLAG"):
                args = sync_offset(r["offset"]), unsigned(r["value"])
            elif op == "BARRIER":
                args = (unsigned(r["group"], 7),)
            elif op == "ADD":
                args = tuple(unsigned(r[k]) for k in ("lhs", "rhs", "dst", "bytes"))
            elif op == "WAIT_ALL":
                args = ()
            else:
                raise ValueError(f"unsupported PGAS instruction {op!r}")
            yield index, op, *args


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument(
        "input", type=Path, help="workload.json or chip_swimlane_records.json"
    )
    parser.add_argument("--trace", type=Path)
    args = parser.parse_args()
    command = [
        Path(__file__).resolve().parents[1] / "build/behavioral/wse-task",
    ]
    if args.trace:
        if args.trace.resolve() == args.input.resolve() or (
            args.trace.exists() and args.trace.samefile(args.input)
        ):
            parser.error("trace would overwrite input")
        command.extend(["--trace", args.trace])
    try:
        data = json.loads(args.input.read_text())
        mode = "traffic" if "dma_records" in data else "program"
        lines = [" ".join(map(str, row)) for row in instructions(data)]
    except (ValueError, KeyError, TypeError, OSError) as error:
        parser.error(f"{args.input}: {error}")
    if not lines:
        parser.error("no PGAS instructions")
    # Only decoded fields cross stdin. All issue and completion times come
    # from the C++ simulation, independently of the Python process.
    result = subprocess.run(command, input="\n".join([mode, *lines]), text=True)
    raise SystemExit(result.returncode)


if __name__ == "__main__":
    main()
