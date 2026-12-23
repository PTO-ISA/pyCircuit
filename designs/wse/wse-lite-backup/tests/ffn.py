"""Check both FFN stages against the 32-rank communication geometry."""

import json
import subprocess
import sys
from collections import Counter
from pathlib import Path

case = Path("workloads/ffn_allgather")
program = json.loads((case / "workload.json").read_text())
descriptors = {
    (op["round"], pe["core_id"]): op
    for pe in program["pes"]
    for op in pe["instructions"]
    if op["op"] == "CALENDAR_POST_RECEIVE"
}

assert len(descriptors) == 64
for node in range(32):
    row, col = divmod(node, 8)
    first, second = descriptors[1, node], descriptors[2, node]
    for task, group, size, stride, rank in (
        (first, range(row * 8, row * 8 + 8), 192, 1536, col),
        (second, range(col, 32, 8), 1536, 6144, row),
    ):
        assert task["opcode"] == 1 and not task.get("red_op", 0)
        assert int(task["members"], 0) == 0xFFFFFFFF
        assert int(task["routebits"], 0) == sum(3 << (2 * n) for n in group)
        assert task["dst_addr"] == task["rx_base"] + rank * size
        assert task["rx_capacity"] == 8 * stride
        assert task["row_count"] == 8 and task["row_bytes"] == size
        assert task["src_stride"] == size and task["dst_stride"] == stride
    assert first["rx_base"] == second["src_addr"]

trace = Path("build/test-ffn.json")
result = subprocess.run(
    [
        sys.executable,
        "driver/pypto.py",
        case,
        "--trace",
        trace,
    ],
    stdout=subprocess.PIPE,
    text=True,
    check=True,
)
print(result.stdout, end="")
rounds = []
for line in result.stdout.splitlines():
    if line.startswith("opcode,"):
        fields = line.split(",")
        rounds.append(dict(zip(fields[::2], fields[1::2], strict=True)))

for stats, per_source, flits, fanout in zip(
    rounds, (1536, 12288), (32, 240), (8, 4), strict=True
):
    expected = {
        "tx_bytes": 32 * per_source,
        "tx_flits": 32 * flits,
        "rx_bytes": 32 * per_source * (fanout - 1),
        "rx_flits": 32 * flits * (fanout - 1),
        "read_bytes": 32 * per_source,
        "write_bytes": 32 * per_source * fanout,
        "link_flits": 32 * flits * (fanout - 1),
    }
    for metric, value in expected.items():
        assert int(stats[metric]) == value, (metric, stats[metric], value)
print("PASS FFN row and column traffic, address layout and fanout")

# Validate emitted intervals against independently checked simulator counters.
events = json.loads(trace.read_text())["traceEvents"]
ends = {}
injecting = {1: Counter(), 2: Counter()}
durations = Counter()
traffic = Counter()
for event in events:
    if event["ph"] != "X" or "round" not in event["args"]:
        continue
    track = event["pid"], event["tid"]
    start, duration = event["ts"], event["dur"]
    assert start >= ends.get(track, 0) and duration > 0
    ends[track] = start + duration
    key = event["args"]["round"], event["name"]
    if event["name"] == "Inject":
        injecting[event["args"]["round"]].update(range(start, start + duration))
    durations[key] += duration
    traffic[key] += event["args"].get("bytes", 0)

for phase, stats in enumerate(rounds, 1):
    for name, metric in (
        ("Round", "task_cycles"),
        ("Barrier", "barrier_cycles"),
        ("Prepare", "preparation_cycles"),
        ("Reserved", "reserved_slots"),
        ("Inject", "tx_flits"),
        ("Forward", "link_flits"),
    ):
        assert durations[phase, name] == int(stats[metric])
    assert durations[phase, "Accept"] == 32
    # Independent row or column groups must actually inject in parallel.
    assert max(injecting[phase].values()) >= (4 if phase == 1 else 8)
    # Local deliveries occupy RX too, but are excluded from remote rx_flits.
    assert durations[phase, "Deliver"] == int(stats["rx_flits"]) + int(
        stats["tx_flits"]
    )
    for suffix in ("request", "done"):
        assert traffic[phase, f"Read {suffix}"] == int(stats["read_bytes"])
        assert traffic[phase, f"Write {suffix}"] == int(stats["write_bytes"])
print("PASS swimlane intervals and traffic totals")
