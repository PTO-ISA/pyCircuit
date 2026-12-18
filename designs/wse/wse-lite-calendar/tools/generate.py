"""Emit strided communication descriptors. All addresses and lengths are bytes."""

import argparse

from model.config import COLS, ROWS

HEADER = "# round node opcode red_op dtype members routebits src_addr dst_addr row_count row_bytes src_stride dst_stride rx_base rx_capacity"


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

    def gather(round_id, groups, src, dst, size):
        for group in groups:
            stride = len(group) * size
            route = sum(3 << (2 * node) for node in group)
            for rank, node in enumerate(group):
                yield (
                    round_id,
                    node,
                    1,
                    0,
                    0,
                    hex(members),
                    hex(route),
                    hex(src),
                    hex(dst + rank * size),
                    height,
                    size,
                    size,
                    stride,
                    hex(dst),
                    stride * height,
                )

    # Track the latest partial result at each rank, including ranks which
    # stay idle at a layer of a non-power-of-two tree.
    slot = max(0x1000, width)
    separate = kind == "allreduce"
    location = [
        slot * (2 - n % 2) if separate else 0 for n in range(active_rows * COLS)
    ]

    def stream(phase, node, mask, route, src, dst, reduce=False, local=None):
        op = int(reduce)
        sending = local is None
        task = (
            phase,
            node,
            2 if reduce else 1,
            op,
            op,
            hex(mask),
            hex(route),
            src,
            dst if sending else 0,
            int(sending),
            width if sending else 0,
            width if sending else 0,
            width if sending else 0,
            dst,
            width,
        )
        if separate:
            return (*task, 0 if sending else local)
        return task

    def reduce_groups(phase, groups, mask):
        # Each layer combines pairs of contiguous groups at their low rank.
        distance = 1
        while distance < len(groups[0]):
            for group in groups:
                for i in range(distance, len(group), 2 * distance):
                    path = group[i - distance : i + 1]
                    route = sum(2 << (2 * n) for n in path) | (1 << (2 * path[0]))
                    source, sink = group[i], path[0]
                    dst = (phase + 2) * slot if separate else 0
                    yield stream(
                        phase, source, mask, route, location[source], dst, True
                    )
                    if separate:
                        yield stream(phase, sink, mask, 0, 0, dst, True, location[sink])
                    location[sink] = dst
            phase += 1
            distance *= 2
        return phase

    phase = 1
    if kind in ("collectives", "row_allgather", "allgather", "ffn_allgather"):
        yield from gather(phase, rows, 0, row_base, width)
        phase += 1
    if kind in ("collectives", "reduce"):
        last = rows[-1]
        phase = yield from reduce_groups(phase, [last], sum(1 << n for n in last))
    if kind in ("collectives", "col_allgather", "allgather", "ffn_allgather"):
        yield from gather(phase, zip(*rows, strict=True), row_base, col_base, block)

    if kind == "allreduce":
        phase = yield from reduce_groups(phase, rows, members)
        roots = [row[0] for row in rows]
        phase = yield from reduce_groups(phase, [roots], members)
    if kind in ("broadcast", "allreduce"):
        # The first row receives a local copy at every node, including root.
        route = sum(3 << (2 * n) for n in rows[0])
        yield stream(phase, 0, members, route, location[0], width)
        if active_rows > 1:
            for column in zip(*rows, strict=True):
                route = sum(3 << (2 * n) for n in column) ^ (1 << (2 * column[0]))
                yield stream(phase + 1, column[0], members, route, width, width)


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
    print(HEADER + (" local_addr" if args.kind == "allreduce" else ""))
    for descriptor in generate(args.kind, args.active_rows, args.count):
        if args.kind == "allreduce":
            descriptor = [
                hex(x) if i in (7, 8, 13, 15) else x for i, x in enumerate(descriptor)
            ]
        print(*descriptor, sep="\t")
