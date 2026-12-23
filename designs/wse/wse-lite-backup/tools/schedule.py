"""Compile inline Calendar instructions to calreg.json offline."""

import argparse
import json
from collections import defaultdict
from itertools import pairwise
from pathlib import Path

ROWS, COLS = 5, 8
PAYLOAD, ARM = 52, 8
# Extra drain time before retirement: local operand read plus arithmetic.
REDUCE_TAIL = 1 + 4


def visits(source, route):
    """Return (router, delay, ingress) along the induced multicast tree."""
    path = {n for n in range(ROWS * COLS) if route >> (2 * n) & 2}
    if source not in path:
        raise ValueError(f"missing source {source} on route")
    seen = set()
    pending = [(source, None, 0, 1)]
    while pending:
        n, parent, depth, ingress = pending.pop()
        if n in seen:
            raise ValueError("cyclic route")
        seen.add(n)
        yield n, depth, ingress
        row, col = divmod(n, COLS)
        # The port bit describes the direction back to the parent.
        for r, c, port in (
            (row - 1, col, 8),
            (row, col + 1, 16),
            (row + 1, col, 2),
            (row, col - 1, 4),
        ):
            if 0 <= r < ROWS and 0 <= c < COLS:
                peer = r * COLS + c
                if peer in path and peer != parent:
                    pending.append((peer, n, depth + 1, port))
    if seen != path:
        raise ValueError("disconnected route")


def earliest(tree, tables):
    """Move the entire tree past conflicts, using gaps before later reservations."""
    start = ARM + 1
    while True:
        candidate = start
        for (node, delay), (_, length) in tree.items():
            arrival = start + delay
            for tick, duration, _, _ in tables[node]:
                end = tick + duration
                if arrival < end and tick < arrival + length:
                    candidate = max(candidate, end - delay)
        if candidate == start:
            return start
        start = candidate


def schedule(tasks):
    trees = defaultdict(dict)
    for source, route, rows, width in tasks:
        if not rows:
            continue
        length = rows * ((width + PAYLOAD - 1) // PAYLOAD)
        for n, delay, port in visits(source, route):
            ports, duration = trees[source].get((n, delay), (0, 0))
            trees[source][n, delay] = ports | port, max(duration, length)
    tables = defaultdict(list)
    deadline = ARM + 8
    while trees:
        start, source = min((earliest(tree, tables), s) for s, tree in trees.items())
        for (node, delay), (ports, duration) in trees.pop(source).items():
            tick = start + delay
            tables[node].append((tick, duration, source, ports))
            deadline = max(deadline, tick + duration + 8)
    for table in tables.values():
        table.sort()
        if len(table) > 64 or any(a[0] + a[1] > b[0] for a, b in pairwise(table)):
            raise ValueError("incompatible windows, try separate loads")
    return tables, deadline


def compile_calreg(path, shared):
    batches = {}
    data = json.loads(path.read_text())
    for pe in data.get("pes", [data]):
        source = pe["core_id"]
        for post in pe["instructions"]:
            if post.get("op") != "CALENDAR_POST_RECEIVE" or post["opcode"] == 7:
                continue
            phase, opcode = post["round"], post["opcode"]
            members = int(str(post["members"]), 0)
            images = batches.setdefault(1 if shared else phase, {})
            mask, tasks = images.setdefault(opcode, (members, []))
            if mask != members:
                raise ValueError("inconsistent members for a resident opcode")
            if rows := post.get("row_count", 0):
                tasks.append(
                    (source, int(str(post["routebits"]), 0), rows, post["row_bytes"])
                )

    loads = []
    previous = None
    for first, images in sorted(batches.items()):
        # Consecutive equal tiles can keep their windows across barriers.
        if images == previous:
            continue
        schedules = []
        loads.append(
            {
                "first_round": first if previous is not None else 1,
                "schedules": schedules,
            }
        )
        previous = images
        for opcode, (members, tasks) in sorted(images.items()):
            tables, deadline = schedule(tasks)
            if 2 <= opcode <= 4:
                deadline += REDUCE_TAIL
            windows = [
                {
                    "node": node,
                    "start": tick,
                    "duration": duration,
                    "source": source,
                    "ports": ports,
                }
                for node, table in sorted(tables.items())
                for tick, duration, source, ports in table
            ]
            schedules.append(
                {
                    "opcode": opcode,
                    "members": hex(members),
                    "arm": ARM,
                    "deadline": deadline,
                    "windows": windows,
                }
            )
    return {"loads": loads}


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("tasks", type=Path)
    parser.add_argument(
        "--shared", action="store_true", help="merge rounds into one load"
    )
    args = parser.parse_args()
    print(json.dumps(compile_calreg(args.tasks, args.shared), indent=2))
