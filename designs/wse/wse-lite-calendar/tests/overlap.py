"""Check tiled reduction dependencies, actual overlap and the serial baseline."""

import json
import subprocess
import sys
from collections import defaultdict
from pathlib import Path

case = Path("workloads/allreduce_overlap")
binary = "build/behavioral/wse-task"
tile = 4096
ranks = range(8)
tasks = defaultdict(list)
for line in (case / "workload.tsv").read_text().splitlines():
    if fields := line.partition("#")[0].split():
        tasks[int(fields[0])].append(fields[1:])

# Each symbol identifies a rank and a tile. A round reads only the snapshot
# committed by preceding rounds, regardless of the interleaving of TSV rows.
memory = {
    (n, (2 - n % 2) * 4 * tile + i * tile): {(n, i)} for n in ranks for i in range(4)
}
for rows in tasks.values():
    previous = memory.copy()
    for node, op, *args in rows:
        n = int(node)
        if op == "ADD":
            a, b, dst, size = (int(x, 0) for x in args)
            left, right = previous[n, a], previous[n, b]
            assert size == tile and left.isdisjoint(right)
            memory[n, dst] = left | right
        else:
            red, _, _, route, src, dst, count, size, *_ = (int(x, 0) for x in args)
            assert not red and count == 1 and size % tile == 0
            for peer in ranks:
                if route >> (2 * peer) & 1:
                    for off in range(0, size, tile):
                        memory[peer, dst + off] = previous[n, src + off]
for n in ranks:
    for i in range(4):
        assert memory[n, (4 + i) * tile] == {(peer, i) for peer in ranks}


def run(directory, name):
    trace = Path(f"build/test-{name}.json")
    subprocess.run([binary, "--case", directory, "--trace", trace], check=True)
    events = json.loads(trace.read_text())["traceEvents"]
    return [event for event in events if event["ph"] == "X"]


def end(event):
    return event["ts"] + event["dur"]


events = run(case, "overlap")
retire = {e["args"]["round"]: e["ts"] for e in events if e["name"] == "Retire"}
streams = defaultdict(dict)
for event in events:
    r = event["args"]["round"]
    name = event["name"]
    if name == "Launch" and r > 1:
        assert event["ts"] > retire[r - 1]
    if name in ("ADD done", "Write done"):
        assert end(event) <= retire[r]
    if name in ("Deliver", "ADD issue"):
        streams[r, event["pid"]][name] = event

# Require real simultaneous RX and ADD issue at every combining rank.
for layer, distance in enumerate((1, 2, 4)):
    for r in range(5 * layer + 2, 5 * layer + 5):
        for n in range(0, 8, 2 * distance):
            pair = streams[r, n + 2]
            rx, add = pair["Deliver"], pair["ADD issue"]
            assert max(rx["ts"], add["ts"]) < min(end(rx), end(add))
            assert add["args"]["bytes"] == tile

serial = Path("build/serial")
serial.mkdir(exist_ok=True)
with (serial / "workload.tsv").open("w") as out:
    subprocess.run(
        [sys.executable, "-m", "tools.tiles", "--serial"], stdout=out, check=True
    )
with (serial / "calreg.tsv").open("w") as out:
    subprocess.run(
        [sys.executable, "tools/schedule.py", serial / "workload.tsv"],
        stdout=out,
        check=True,
    )
baseline = run(serial, "serial")


def total(trace, name):
    return sum(e["args"]["bytes"] for e in trace if e["name"] == name)


for name in ("ADD done", "Read request", "Write done"):
    assert total(events, name) == total(baseline, name) > 0
assert max(map(end, events)) < max(map(end, baseline))

# Reading the tile currently being received would break the barrier contract.
bad = Path("build/early-add.tsv")
early = (case / "workload.tsv").read_text().splitlines()
for i, line in enumerate(early):
    fields = line.split()
    if fields[:3] == ["2", "0", "ADD"]:
        fields[4] = hex(0x18000 + tile)
        early[i] = " ".join(fields)
        break
bad.write_text("\n".join(early) + "\n")
result = subprocess.run(
    [binary, "--tasks", bad, "--calreg", case / "calreg.tsv"], capture_output=True
)
assert result.returncode != 0
print(
    "PASS tiled AllReduce contributors, barriers, simultaneous RX/ADD and serial comparison"
)
