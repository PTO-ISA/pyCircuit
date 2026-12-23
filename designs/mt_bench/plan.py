"""Single source of truth for the mt_bench design.

42 independent leaves. Each leaf owns a private table of LEAF_SIZES[i] byte
lanes and performs one dynamic-index read-modify-write per Work, so the emitted
code stays O(1) while the runtime work grows linearly with the table size.

Every leaf also keeps a register-backed `snap` output: Work stores the
pre-update accumulator plus one into it, so the compiler keeps a real register
q instead of folding the copy away. The port is the old-Q snapshot of that
register; the two-level hierarchy leaves it unread.

Leaf sizes are calibrated on this machine: one table entry costs about 32.7 ns
of Work (two lane loops per entry: one indexed read and one indexed write).
The sizes follow a geometric series in single-Work duration from 5.2 us to
19.9 us (3.33 % per step), so every leaf lands inside the 5-20 us window and
every leaf is distinguishable from every other one.

Group assignment keeps the three groups balanced when they are executed as
three sequential dispatch batches: the smallest group (10 leaves) gets the
largest tables, the largest group (20 leaves) gets the smallest tables.
"""

LEAF_SIZES = [
    # group A (10 leaves)
    640,
    622,
    605,
    588,
    572,
    556,
    541,
    526,
    511,
    497,
    # group B (12 leaves)
    483,
    470,
    457,
    444,
    432,
    420,
    408,
    397,
    386,
    375,
    365,
    355,
    # group C (20 leaves)
    345,
    335,
    326,
    317,
    308,
    299,
    291,
    283,
    275,
    268,
    260,
    253,
    246,
    239,
    233,
    226,
    220,
    214,
    208,
    202,
]

GROUP_SIZES = {"A": 10, "B": 12, "C": 20}

# Seed offsets the top applies to each group, and the weights it mixes the
# three group results with.
GROUP_SEEDS = {"A": 61, "B": 4093, "C": 65521}
GROUP_WEIGHTS = {"A": 3, "B": 5, "C": 7}


# Per-leaf input salt, accumulator seed and snapshot seed.
def leaf_salt(index):
    return (0x9E3779B9 * (index + 1)) & 0xFFFFFFFF


def leaf_seed(index):
    return (2654435761 * (index + 1)) & 0xFFFFFFFF


def leaf_snap_init(index):
    return (0x85EBCA6B * (index + 1)) & 0xFFFFFFFF


def leaf_init(index):
    return (index * 37 + 11) & 0xFF


def group_members():
    members, cursor = {}, 0
    for name, count in GROUP_SIZES.items():
        members[name] = list(range(cursor, cursor + count))
        cursor += count
    return members


def summarise():
    ordered = sorted(LEAF_SIZES)
    gaps = [ordered[i + 1] / ordered[i] - 1.0 for i in range(len(ordered) - 1)]
    return {
        "count": len(LEAF_SIZES),
        "min": min(LEAF_SIZES),
        "max": max(LEAF_SIZES),
        "sum": sum(LEAF_SIZES),
        "min_relative_gap": min(gaps),
    }


if __name__ == "__main__":
    print(summarise())
