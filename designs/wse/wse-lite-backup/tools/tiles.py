"""Split the tree AllReduce into ordinary copies and local vector additions."""

import argparse
from model.config import PAYLOAD_BYTES
from tools.generate import emit, generate


def vector_add(lhs, rhs, dst, length):
    for offset in range(0, length, PAYLOAD_BYTES):
        size = min(PAYLOAD_BYTES, length - offset)
        yield {"op": "TLOAD", "addr": lhs + offset, "bytes": size, "dst": "L0"}
        yield {"op": "TLOAD", "addr": rhs + offset, "bytes": size, "dst": "L1"}
        yield {"op": "TADD", "lhs": "L0", "rhs": "L1", "dst": "L2", "bytes": size}
        yield {"op": "TSTORE", "addr": dst + offset, "bytes": size, "src": "L2"}


def tiled_allreduce(words, tiles, serial=False):
    """Use the same tree, buffers and broadcast for both execution orders."""
    if not 1 <= tiles <= words:
        raise ValueError("expected 1 <= tiles <= words")
    width = 4 * words
    # Eight ranks use slots 1..5 for inputs and partial sums. Reuse slot 6
    # for remote operands after each layer's final ADD has drained.
    scratch = 6 * max(width, 0x1000)
    if scratch + width > 2**32:
        raise ValueError("tensor exceeds 32-bit local address space")
    for opcode, members, tasks, _ in generate("allreduce", active_rows=1, count=words):
        if opcode == 1:
            yield 5, members, tasks, {}
            return
        # Copy tile i while computing tile i-1. Opcode 7 is a local rendezvous
        # for the final tile, or each tile in the serial baseline.
        rounds = [({}, {}) for _ in range(2 * tiles if serial else tiles + 1)]
        for source, send in tasks.items():
            if not send.get("row_count"):
                continue
            route = int(send["routebits"], 0)
            sink = next(n for n in tasks if route >> (2 * n) & 1)
            recv = tasks[sink]
            for i in range(tiles):
                offset = 4 * (i * words // tiles)
                size = 4 * ((i + 1) * words // tiles) - offset
                index = 2 * i if serial else i
                remote = scratch + offset
                rounds[index][0][source] = {
                    "routebits": send["routebits"],
                    "src_addr": send["src_addr"] + offset,
                    "dst_addr": remote,
                    "row_count": 1,
                    "row_bytes": size,
                    "rx_capacity": 0,
                }
                rounds[index + 1][1][sink] = vector_add(
                    recv["local_addr"] + offset, remote, send["dst_addr"] + offset, size
                )
        for transfers, compute in rounds:
            if transfers:
                yield 1, members, transfers, compute
            else:
                yield 7, sum(1 << n for n in compute), {}, compute


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--words", type=int, default=4096, help="FP32 words per rank")
    parser.add_argument("--tiles", type=int, default=4)
    parser.add_argument("--serial", action="store_true", help="separate copy and ADD")
    args = parser.parse_args()
    emit(tiled_allreduce(args.words, args.tiles, args.serial))
