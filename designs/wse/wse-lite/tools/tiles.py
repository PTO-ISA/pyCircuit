"""Split the tree AllReduce into ordinary copies and local vector additions."""

import argparse
from itertools import groupby

from tools.generate import HEADER, generate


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
    phase = 1
    tree = generate("allreduce", active_rows=1, count=words)
    for _, layer in groupby(tree, key=lambda task: task[0]):
        tasks = list(layer)
        if not tasks[0][3]:
            # Broadcast the complete vector with its own resident windows.
            yield (phase, 0, 5, *tasks[0][3:15])
            return
        rounds = [[] for _ in range(2 * tiles if serial else tiles + 1)]
        for send, recv in zip(tasks[::2], tasks[1::2], strict=True):
            for i in range(tiles):
                offset = 4 * (i * words // tiles)
                size = 4 * ((i + 1) * words // tiles) - offset
                index = 2 * i if serial else i
                remote = scratch + offset
                rounds[index].append(
                    (
                        phase + index,
                        send[1],
                        1,
                        0,
                        0,
                        send[5],
                        send[6],
                        hex(send[7] + offset),
                        hex(remote),
                        1,
                        size,
                        size,
                        size,
                        0,
                        0,
                    )
                )
                rounds[index + 1].append(
                    (
                        phase + index + 1,
                        recv[1],
                        "ADD",
                        hex(recv[15] + offset),
                        hex(remote),
                        hex(send[8] + offset),
                        size,
                    )
                )
        for tasks_in_round in rounds:
            yield from tasks_in_round
        phase += len(rounds)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--words", type=int, default=4096, help="FP32 words per rank")
    parser.add_argument("--tiles", type=int, default=4)
    parser.add_argument("--serial", action="store_true", help="separate copy and ADD")
    args = parser.parse_args()
    print(HEADER)
    print("# round node ADD lhs rhs dst bytes")
    for row in tiled_allreduce(args.words, args.tiles, args.serial):
        print(*row, sep="\t")
