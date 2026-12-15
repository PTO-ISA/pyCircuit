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

    if kind in ("collectives", "row_allgather", "ffn_allgather"):
        yield from gather(1, rows, 0, row_base, width)
    if kind in ("collectives", "reduce"):
        last = rows[-1]
        group = sum(1 << n for n in last)
        for node in last:
            route = sum(2 << (2 * n) for n in range(node, last.stop))
            route |= 1 << (2 * last[-1])
            yield (
                2 if kind == "collectives" else 1,
                node,
                2,
                1,
                1,
                hex(group),
                hex(route),
                0,
                col_base,
                1,
                width,
                width,
                width,
                col_base,
                width,
            )
    if kind in ("collectives", "col_allgather", "ffn_allgather"):
        round_id = 2 if ffn else (3 if kind == "collectives" else 1)
        yield from gather(round_id, zip(*rows, strict=True), row_base, col_base, block)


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
    print(HEADER)
    for descriptor in generate(args.kind, args.active_rows, args.count):
        print(*descriptor, sep="\t")
