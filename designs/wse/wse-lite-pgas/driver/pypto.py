"""Replay PE instruction streams, Capture v2 or native PyPTO DMA records."""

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


def load_program(path, trace, core):
    """Materialize one ordered stream per instance, without using host time."""
    if path.is_dir():
        path /= (
            "manifest.json" if (path / "manifest.json").exists() else "workload.json"
        )

    def protect(src):
        if trace and (
            src.resolve() == trace.resolve() or (trace.exists() and trace.samefile(src))
        ):
            raise ValueError("trace would overwrite input")

    # Some captures encode FP sentinels such as -Infinity. Carry their
    # spelling as text so the output remains standard JSON.
    protect(path)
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
        protect(src)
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
    if args.trace:
        command.extend(["--trace", args.trace])
    try:
        data = load_program(args.input, args.trace, core)
        mode = "traffic" if "dma_records" in data else "program"
        lines = [" ".join(map(str, row)) for row in instructions(data, core)]
    except (ValueError, KeyError, TypeError, OSError) as error:
        parser.error(f"{args.input}: {error}")
    if not lines:
        parser.error("no instructions for selected target")
    result = subprocess.run(command, input="\n".join([mode, *lines]), text=True)
    raise SystemExit(result.returncode)


if __name__ == "__main__":
    main()
