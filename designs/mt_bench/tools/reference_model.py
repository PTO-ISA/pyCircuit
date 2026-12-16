"""Independent Python oracle for the mt_bench hash chain.

Reproduces the leaf read-modify-write, the group xor tree and the top hash
without looking at the simulator output. Models the committed hierarchical
assembly (top -> 3 groups -> 42 leaves). The observable is the per-cycle u32
value that bench_driver samples after the clock-high Step.

    python3 tools/reference_model.py --cycles 128 --out /tmp/ref.bin
"""

from __future__ import annotations

import argparse
import struct
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT))

from plan import (  # noqa: E402
    GROUP_SEEDS,
    GROUP_WEIGHTS,
    LEAF_SIZES,
    group_members,
    leaf_init,
    leaf_salt,
    leaf_seed,
    leaf_snap_init,
)

MASK32 = 0xFFFFFFFF


def rotl8(value, amount):
    return ((value << amount) | (value >> (8 - amount))) & 0xFF


class Leaf:
    def __init__(self, index):
        self.size = LEAF_SIZES[index]
        self.table = [leaf_init(index)] * self.size
        self.pos = 0
        self.acc = leaf_seed(index)
        self.snap = leaf_snap_init(index)

    def work(self, seed):
        """Return (acc_next, snap_q) and commit the next register state.

        Work observes committed q values: the group accumulator is the next
        acc, while the `snap` output port is the old q of the snapshot
        register. The snapshot register itself takes acc_q + 1.
        """
        idx = self.pos % self.size
        value = self.table[idx]
        value = rotl8(value, 3) ^ (((seed & 0xFF) + (self.pos & 0xFF)) & 0xFF)
        self.table[idx] = value
        acc_q = self.acc
        snap_q = self.snap
        acc_next = (acc_q * 1664525 + value + 1013904223) & MASK32
        self.snap = (acc_q + 1) & MASK32
        self.acc = acc_next
        self.pos += 1
        return acc_next, snap_q


def xor_tree(values):
    values = list(values)
    while len(values) > 1:
        merged = [values[i] ^ values[i + 1] for i in range(0, len(values) - 1, 2)]
        if len(values) % 2:
            merged.append(values[-1])
        values = merged
    return values[0]


def run(cycles, commits_per_cycle=1):
    members = group_members()
    leaves = [Leaf(index) for index in range(len(LEAF_SIZES))]
    outputs = []
    hash_value = 0
    for cycle in range(cycles):
        seed = (0x9E3779B9 * (cycle + 1) + 0x12345678) & MASK32
        mixed = 0
        for name, group in members.items():
            group_seed = (seed ^ GROUP_SEEDS[name]) & MASK32
            values = []
            for index in group:
                value = 0
                for _ in range(commits_per_cycle):
                    value, _snap = leaves[index].work(
                        (group_seed ^ leaf_salt(index)) & MASK32
                    )
                values.append(value)
            mixed ^= xor_tree(values) * GROUP_WEIGHTS[name]
        hash_value = (hash_value * 1664525 + mixed + 1013904223) & MASK32
        outputs.append(hash_value)
    return outputs


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--cycles", type=int, default=128)
    parser.add_argument("--out", type=Path, default=None)
    parser.add_argument("--commits", type=int, default=1)
    args = parser.parse_args()
    values = run(args.cycles, args.commits)
    if args.out:
        args.out.write_bytes(struct.pack(f"<{len(values)}I", *values))
        print("wrote", args.out, "sha256 follows")
    print("first", values[:4], "last", values[-1])
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
