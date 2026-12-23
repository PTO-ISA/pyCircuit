"""Emit a static Calendar PE program. All addresses and lengths are bytes."""

import argparse
import json
from collections import defaultdict

from model.config import COLS, ROWS


def program(rounds):
    """Materialize the post, alignment and completion of every participant."""
    streams = defaultdict(list)
    for phase, (opcode, members, tasks, compute) in enumerate(rounds, 1):
        for n in range(members.bit_length()):
            if not members & (1 << n):
                continue
            post = dict(
                op="CALENDAR_POST_RECEIVE",
                round=phase,
                opcode=opcode,
                members=hex(members),
                **tasks.get(n, {}),
            )
            if opcode == 2:
                post.update(red_op=1, dtype=1)
            if n in compute:
                post["fence"] = True
            streams[n].append(post)
            streams[n].append({"op": "CALENDAR_ALIGN", "round": phase})
            streams[n].extend(compute.get(n, ()))
            streams[n].append({"op": "CALENDAR_WAIT_ROUND", "round": phase})
    return {
        "pes": [
            {"core_id": n, "pe_id": 0, "instructions": code}
            for n, code in sorted(streams.items())
        ]
    }


def emit(rounds):
    # Keep large tiled programs readable, with one instruction per line.
    streams = []
    for pe in program(rounds)["pes"]:
        code = ",\n      ".join(map(json.dumps, pe["instructions"]))
        core = pe["core_id"]
        streams.append(
            f'    {{"core_id": {core}, "pe_id": 0, "instructions": [\n      {code}\n    ]}}'
        )
    print('{\n  "pes": [\n' + ",\n".join(streams) + "\n  ]\n}")


def generate(kind="collectives", active_rows=ROWS, count=1):
    ffn = kind == "ffn_allgather"
    if ffn:
        active_rows = 4
    members = (1 << (active_rows * COLS)) - 1
    rows = [range(row * COLS, (row + 1) * COLS) for row in range(active_rows)]
    height = 8 if ffn else 1
    width = 192 if ffn else count * 4
    block = width * COLS
    row_base = 0x2000 if ffn else width
    col_base = 0x8000 if ffn else width + block

    def gather(groups, src, dst, size):
        tasks = {}
        for group in groups:
            stride = len(group) * size
            route = sum(3 << (2 * node) for node in group)
            for rank, node in enumerate(group):
                tasks[node] = {
                    "routebits": hex(route),
                    "src_addr": src,
                    "dst_addr": dst + rank * size,
                    "row_count": height,
                    "row_bytes": size,
                    "src_stride": size,
                    "dst_stride": stride,
                    "rx_base": dst,
                    "rx_capacity": stride * height,
                }
        return 1, members, tasks, {}

    # Track the latest partial result at each rank, including ranks which
    # stay idle at a layer of a non-power-of-two tree.
    slot = max(0x1000, width)
    separate = kind == "allreduce"
    location = [
        slot * (2 - n % 2) if separate else 0 for n in range(active_rows * COLS)
    ]

    def stream(route, src, dst):
        return {
            "routebits": hex(route),
            "src_addr": src,
            "dst_addr": dst,
            "row_count": 1,
            "row_bytes": width,
            "rx_base": dst,
            "rx_capacity": width,
        }

    def reduce_groups(groups, mask):
        nonlocal phase
        distance = 1
        while distance < len(groups[0]):
            tasks = {}
            for group in groups:
                for i in range(distance, len(group), 2 * distance):
                    path = group[i - distance : i + 1]
                    route = sum(2 << (2 * n) for n in path) | (1 << (2 * path[0]))
                    source, sink = group[i], path[0]
                    dst = (phase + 2) * slot if separate else 0
                    tasks[source] = stream(route, location[source], dst)
                    if separate:
                        tasks[sink] = {
                            "rx_base": dst,
                            "rx_capacity": width,
                            "local_addr": location[sink],
                        }
                    location[sink] = dst
            yield 2, mask, tasks, {}
            phase += 1
            distance *= 2

    phase = 1
    if kind in ("collectives", "row_allgather", "allgather", "ffn_allgather"):
        yield gather(rows, 0, row_base, width)
        phase += 1
    if kind in ("collectives", "reduce"):
        last = rows[-1]
        yield from reduce_groups([last], sum(1 << n for n in last))
    if kind in ("collectives", "col_allgather", "allgather", "ffn_allgather"):
        yield gather(zip(*rows, strict=True), row_base, col_base, block)

    if kind == "allreduce":
        yield from reduce_groups(rows, members)
        yield from reduce_groups([[row[0] for row in rows]], members)
    if kind in ("broadcast", "allreduce"):
        route = sum(3 << (2 * n) for n in rows[0])
        yield 1, members, {0: stream(route, location[0], width)}, {}
        if active_rows > 1:
            tasks = {}
            for column in zip(*rows, strict=True):
                route = sum(3 << (2 * n) for n in column) ^ (1 << (2 * column[0]))
                tasks[column[0]] = stream(route, width, width)
            yield 1, members, tasks, {}


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument(
        "--kind",
        default="collectives",
        choices=(
            "collectives",
            "row_allgather",
            "col_allgather",
            "reduce",
            "allgather",
            "allreduce",
            "broadcast",
            "ffn_allgather",
        ),
    )
    parser.add_argument(
        "--active-rows", type=int, choices=range(1, ROWS + 1), default=ROWS
    )
    parser.add_argument(
        "--count", type=int, default=1, help="32-bit words per initial shard"
    )
    args = parser.parse_args()
    emit(generate(args.kind, args.active_rows, args.count))
