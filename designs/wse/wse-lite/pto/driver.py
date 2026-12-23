"""Bind verified PTOAS Linx functions to WSE-Lite PE instruction streams."""

import argparse
import json
import subprocess
from pathlib import Path


def index(value, limit, name):
    if type(value) is not int or not 0 <= value < limit:
        raise ValueError(f"{name} must be an integer in [0, {limit})")
    return value


def memory(arg, shape):
    rows, cols = shape
    address = index(arg["addr"], 2**32, "addr")
    stride = arg.get("stride", cols * 4)
    if (
        type(stride) is not int
        or not cols * 4 <= stride < 2**32
        or stride % 4
        or address % 4
        or address + (rows - 1) * stride + cols * 4 > 2**32
    ):
        raise ValueError("invalid FP32 view address or row stride")
    return {"addr": address, "stride": stride, "bytes": rows * cols * 4}


def lower_call(func, call, first_tile):
    """Allocate private tile IDs per invocation. Each outs creates a new version."""
    args = call["args"]
    if len(args) != len(func["args"]):
        raise ValueError(f"wrong arity for {call['call']}")
    views = [memory(arg, shape) for arg, shape in zip(args, func["args"], strict=True)]
    tiles = {
        slot: {
            "memory_space": "LocalTileReg",
            "id": first_tile + slot - len(args),
            "version": 0,
            **tile,
        }
        for slot, tile in enumerate(func["tiles"], start=len(args))
    }
    for op in func["ops"]:
        name = op["op"].removeprefix("linx.").upper()
        operands = op["inputs"]
        out = op["out"]
        record = {"op": name, "dtype": "fp32", "function": call["call"]}
        if name == "TLOAD":
            src = operands[0]
            record.update(views[src])
            if "data" in args[src]:
                data = args[src]["data"]
                if len(data) * 4 != record["bytes"] or not all(
                    type(x) in (float, int) for x in data
                ):
                    raise ValueError("expected one FP32 value per input element")
                record["data"] = data
        else:
            record["inputs"] = [tiles[i] for i in operands]

        if name == "TSTORE":
            record.update(views[out], shape=func["args"][out])
            if "notify" in args[out]:
                binding = args[out]["notify"]
                record["notify"] = {
                    key: index(binding[key], 4, key) for key in ("counter", "spr")
                }
        else:
            tile = tiles[out]
            tiles[out] = {**tile, "version": tile["version"] + 1}
            record.update(outputs=[tiles[out]], shape=tile["shape"])
        yield record


# ndf: implements=WSE-SPEC-004
def deploy(functions, placement):
    """Expand call sites in program order. Other driver instructions stay explicit."""
    streams = []
    occupied = set()
    for pe in placement["pes"]:
        core = index(pe["core_id"], 40, "core_id")
        lane = index(pe["pe_id"], 4, "pe_id")
        if (core, lane) in occupied:
            raise ValueError("duplicate PE stream")
        occupied.add((core, lane))
        instructions = []
        next_tile = 0
        for item in pe["instructions"]:
            if "call" not in item:
                if not isinstance(item.get("op"), str):
                    raise ValueError("expected a Linx call or a driver instruction")
                if "inputs" in item or "outputs" in item:
                    raise ValueError("use a Linx call for Tile operations")
                instructions.append(item)
                continue
            if "op" in item:
                raise ValueError("ambiguous call and driver instruction")
            if item["call"] not in functions:
                raise ValueError(f"unknown Linx function {item['call']}")
            func = functions[item["call"]]
            instructions.extend(lower_call(func, item, next_tile))
            next_tile += len(func["tiles"])
        streams.append({**pe, "instructions": instructions})
    if not any(pe["instructions"] for pe in streams):
        raise ValueError("empty program")
    return {**placement, "pes": streams}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("ir", type=Path)
    parser.add_argument("placement", type=Path)
    parser.add_argument(
        "--importer",
        type=Path,
        default=Path(__file__).resolve().parents[1] / ".pycircuit_out/pto/linx-import",
    )
    parser.add_argument("-o", "--output", type=Path, required=True)
    args = parser.parse_args()
    try:
        if args.output.exists() and any(
            args.output.samefile(src)
            for src in (args.ir, args.placement, args.importer)
        ):
            raise ValueError("output would overwrite input")
        result = subprocess.run(
            [args.importer.resolve(), args.ir], check=True, stdout=subprocess.PIPE
        )
        functions = json.loads(result.stdout)
        workload = deploy(functions, json.loads(args.placement.read_text()))
        text = json.dumps(workload, indent=2, allow_nan=False) + "\n"
        args.output.write_text(text)
    except (
        KeyError,
        OSError,
        ValueError,
        TypeError,
        subprocess.CalledProcessError,
    ) as exc:
        parser.error(str(exc))


if __name__ == "__main__":
    main()
