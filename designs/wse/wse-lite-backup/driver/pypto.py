"""Replay PE instruction streams, Capture v2 or native PyPTO DMA records."""

import argparse
import json
import subprocess
from collections import defaultdict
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


def bitmask(value, bits):
    if isinstance(value, str):
        value = int(value, 0)
    return unsigned(value, (1 << bits) - 1)


def calendar_post(r):
    route = bitmask(r.get("routebits", 0), 80)
    size = unsigned(r.get("row_bytes", 0))
    base = unsigned(r.get("rx_base", 0))
    fence = r.get("fence", False)
    if type(fence) is not bool:
        raise ValueError("Calendar fence must be boolean")
    return (
        unsigned(r["opcode"], 7),
        unsigned(r.get("red_op", 0), 4),
        unsigned(r.get("dtype", 0), 7),
        bitmask(r["members"], 40),
        route & (2**64 - 1),
        route >> 64,
        unsigned(r.get("src_addr", 0)),
        unsigned(r.get("dst_addr", 0)),
        unsigned(r.get("row_count", 0)),
        size,
        unsigned(r.get("src_stride", size)),
        unsigned(r.get("dst_stride", size)),
        base,
        unsigned(r.get("rx_capacity", 2**32 - 1)),
        unsigned(r.get("local_addr", base)),
        int(fence),
    )


def overlaps(task, base, side, start, end):
    size = task["row_bytes"]
    stride = task.get(side + "_stride", size)
    if stride < size or not size:
        raise ValueError("invalid Calendar stride")
    # First row whose end lies after the start of the PE access.
    i = max(0, (start - base - size) // stride + 1)
    return i < task["row_count"] and base + i * stride < end


def check_fenced_accesses(streams, posts):
    """Protect explicit PE memory operations between ALIGN and their fences."""
    writes = defaultdict(list)
    for r in posts:
        if not r.get("row_count"):
            continue
        route = bitmask(r["routebits"], 80)
        for node in range(40):
            if route >> (2 * node) & 1:
                writes[r["round"], node].append(r)

    for pe in streams:
        post = None
        for r in pe["instructions"]:
            op = r.get("op")
            if op == "CALENDAR_POST_RECEIVE":
                post = r if r.get("fence") else None
                sending = receiving = False
            elif (
                post
                and (op or "").startswith("CALENDAR_")
                and r["round"] == post["round"]
            ):
                if op == "CALENDAR_ALIGN":
                    sending = receiving = True
                elif op == "CALENDAR_WAIT_RECEIVE":
                    receiving = False
                elif op == "CALENDAR_DRAIN_SEND":
                    sending = False
                elif op == "CALENDAR_WAIT_ROUND":
                    post = None
            elif post and op in ("TLOAD", "TSTORE") and "addr" in r and "bytes" in r:
                start = unsigned(r["addr"])
                end = start + unsigned(r["bytes"])
                if end > 2**32:
                    raise ValueError(
                        "fenced PTO access crosses the 32-bit address space"
                    )

                if (
                    sending
                    and op == "TSTORE"
                    and post.get("row_count")
                    and overlaps(post, post.get("src_addr", 0), "src", start, end)
                ):
                    raise ValueError("TSTORE overwrites an active Calendar source")
                if receiving:
                    for tx in writes[post["round"], pe["core_id"]]:
                        dst = tx.get("dst_addr", 0)
                        if overlaps(tx, dst, "dst", start, end):
                            raise ValueError(f"{op} accesses a pending Calendar write")
                        if op == "TSTORE" and post.get("red_op"):
                            base = post.get("rx_base", 0)
                            local = post.get("local_addr", base) + dst - base
                            if overlaps(tx, local, "dst", start, end):
                                raise ValueError(
                                    "TSTORE overwrites an active reduction operand"
                                )


def calreg_commands(path):
    for load in json.loads(path.read_text())["loads"]:
        yield "load", unsigned(load["first_round"])
        for table in load["schedules"]:
            yield (
                "schedule",
                unsigned(table["opcode"], 6),
                bitmask(table["members"], 40),
                unsigned(table["arm"]),
                unsigned(table["deadline"]),
            )
            for window in table["windows"]:
                yield (
                    "window",
                    unsigned(window["node"], 39),
                    unsigned(window["start"]),
                    unsigned(window["duration"]),
                    unsigned(window["source"], 39),
                    unsigned(window["ports"], 31),
                )


def protect(src, trace):
    if trace and (
        src.resolve() == trace.resolve() or (trace.exists() and trace.samefile(src))
    ):
        raise ValueError("trace would overwrite input")


def load_program(path, trace, core):
    """Materialize one ordered stream per instance, without using host time."""
    if path.is_dir():
        capture = path / "manifest.json"
        program = path / "workload.json"
        path = capture if capture.exists() and not program.exists() else program

    # Some captures encode FP sentinels such as -Infinity. Carry their
    # spelling as text so the output remains standard JSON.
    protect(path, trace)
    data = json.loads(path.read_text(), parse_constant=str)
    capture = "instances" in data
    if capture:
        if (data["format_version"], data["ssnpu_spec_version"], data["complete"]) != (
            2,
            1,
            True,
        ):
            raise ValueError("expected complete Capture v2 / SSNPU v1")
        streams = data["instances"]
        data["pes"] = []
    else:
        streams = data.get("pes", [data])
    views = 0
    for stream in streams:
        if not capture and "trace_file" not in stream:
            continue
        if "instructions" in stream:
            raise ValueError("choose inline instructions or trace_file")
        src = path.parent / stream["trace_file"]
        protect(src, trace)
        if capture and core is not None and stream["mapping"]["core_id"] != core:
            continue
        records = [
            json.loads(line, parse_constant=str)
            for line in src.read_text().splitlines()
            if line.strip()
        ]
        if not capture:
            stream["instructions"] = records
            continue
        if len(records) != stream["operation_count"]:
            raise ValueError("incorrect operation_count")
        code = []
        for seq, r in enumerate(records):
            if r["instance_op_sequence"] != seq or any(
                r[key] != stream[key]
                for key in ("task_id", "block_id", "subblock_id", "thread_id")
            ):
                raise ValueError("capture thread or sequence mismatch")
            # View records change metadata without issuing a PTO instruction.
            if not r.get("pto_op") and r.get("ir_op") in (
                "tile.transpose_view",
                "tile.reshape_view",
                "tile.view",
                "tile.reshape",
            ):
                views += 1
            else:
                code.append(r)
        data["pes"].append({**stream["mapping"], "instructions": code})
    if views:
        print(f"capture,metadata_views,{views}", flush=True)
    return data


def shared_access(r):
    def shared(operands):
        return any(x.get("memory_space") == "SharedTileReg" for x in operands)

    return int(shared(r.get("inputs", []))) | (int(shared(r.get("outputs", []))) << 1)


def instructions(data, core=None):
    # The capture describes traffic only. Do not replay CPU timings or infer
    # waits from the order in which the host happened to complete requests.
    if "dma_records" in data:
        if "pes" in data:
            raise ValueError("choose either pes or dma_records")
        for r in data["dma_records"]:
            if r["phase"] == "submit" and (core is None or r["core_id"] == core):
                yield lane(r), "DMA_GET", *transfer(r, False)
        return
    for group in data.get("groups", []):
        members = [
            lane(m) for m in group["members"] if core is None or m["core_id"] == core
        ]
        if members or core is None:
            yield "GROUP", unsigned(group["id"], 7), *members
    streams = [data] if "instructions" in data else data["pes"]
    # Standalone Core: model a flag produced by an omitted peer as external.
    external = set()
    if core is not None:
        for pe in streams:
            if pe["core_id"] != core:
                for r in pe["instructions"]:
                    if r.get("op") == "SIGNAL":
                        external.add((r["offset"], r["value"]))
                    if "notify_offset" in r:
                        external.add((r["notify_offset"], r["notify_value"]))
    for pe in streams:
        index = lane(pe)
        if core is not None and pe["core_id"] != core:
            continue
        for r in pe["instructions"]:
            op = r.get("op")
            if not op and r.get("pto_op"):
                op = r["pto_op"].removeprefix("pto.").upper().replace(".", "_")
            if op in ("DMA_GET", "DMA_PUT"):
                descriptor = {**pe, **r}
                if lane(descriptor) != index:
                    raise ValueError("instruction does not belong to this PE")
                args = transfer(descriptor, op == "DMA_PUT")
            elif op in ("WAIT_EVENT", "RELEASE_EVENT"):
                args = (request_id(r),)
            elif op in ("SIGNAL", "WAIT_FLAG"):
                args = sync_offset(r["offset"]), unsigned(r["value"])
                if op == "WAIT_FLAG" and args in external:
                    op = "EXTERNAL_FLAG"
            elif op in (
                "CALENDAR_POST_RECEIVE",
                "CALENDAR_ALIGN",
                "CALENDAR_DRAIN_SEND",
                "CALENDAR_WAIT_RECEIVE",
                "CALENDAR_WAIT_ROUND",
            ):
                if core is not None or index % 4:
                    raise ValueError("Calendar needs SoC mode and PE 0")
                args = (unsigned(r["round"]),)
                if op == "CALENDAR_POST_RECEIVE":
                    args += calendar_post(r)
            elif op == "BARRIER":
                args = (unsigned(r["group"], 7),)
            elif isinstance(op, str) and op.startswith("T") and op.isidentifier():
                record = json.dumps(
                    r, ensure_ascii=True, allow_nan=False, separators=(",", ":")
                )
                yield index, "PTO", op, shared_access(r), record
                continue
            elif op == "WAIT_ALL":
                args = ()
            else:
                raise ValueError(f"unsupported PE instruction {op!r}")
            yield index, op, *args


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("input", type=Path, help="workload file or capture directory")
    parser.add_argument("--target", choices=("core", "soc"), default="soc")
    parser.add_argument("--core-id", type=int, choices=range(40), metavar="N")
    parser.add_argument("--trace", type=Path)
    parser.add_argument("--calreg", type=Path, help="override the case's calreg.json")
    parser.add_argument("--check-fault", action="store_true", help=argparse.SUPPRESS)
    args = parser.parse_args()
    build = Path(__file__).resolve().parents[1] / "build"
    if args.target == "core":
        core = args.core_id or 0
        command = [build / "core/behavioral/wse-task", "--core-id", str(core)]
    else:
        if args.core_id is not None:
            parser.error("--core-id requires --target core")
        core = None
        command = [build / "behavioral/wse-task"]

    try:
        data = load_program(args.input, args.trace, core)
        if args.check_fault:
            if core is not None or args.trace:
                parser.error("fault injection requires SoC without trace")
            command.append("--check-fault")
        if args.trace:
            command.extend(["--trace", args.trace])
        mode = "traffic" if "dma_records" in data else "program"
        lines = [" ".join(map(str, row)) for row in instructions(data, core)]
        streams = [data] if "instructions" in data else data.get("pes", [])
        posts = [
            op
            for pe in streams
            for op in pe["instructions"]
            if op.get("op") == "CALENDAR_POST_RECEIVE"
        ]
        if any(post.get("fence") for post in posts):
            check_fenced_accesses(streams, posts)
        if any(post["opcode"] != 7 for post in posts):
            directory = args.input if args.input.is_dir() else args.input.parent
            calreg = args.calreg or directory / "calreg.json"
            protect(calreg, args.trace)
            lines.append("CALREG")
            lines.extend(" ".join(map(str, row)) for row in calreg_commands(calreg))
        elif args.calreg:
            raise ValueError("CalReg requires Calendar communication")
    except (ValueError, KeyError, TypeError, OSError) as error:
        parser.error(f"{args.input}: {error}")
    if not lines:
        parser.error("no instructions for selected target")
    result = subprocess.run(command, input="\n".join([mode, *lines]), text=True)
    raise SystemExit(result.returncode)


if __name__ == "__main__":
    main()
