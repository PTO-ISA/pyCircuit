"""Check tiled reduction dependencies, actual overlap and the serial baseline."""

import json
import subprocess
import sys
from collections import defaultdict
from pathlib import Path

case = Path("workloads/allreduce_overlap")
driver = [sys.executable, "driver/pypto.py"]
tile = 4096
ranks = range(8)
program = json.loads((case / "workload.json").read_text())
tasks = defaultdict(list)
for pe in program["pes"]:
    for op in pe["instructions"]:
        if op["op"] == "CALENDAR_POST_RECEIVE":
            phase = op["round"]
        tasks[phase].append((pe["core_id"], op))

# Track each word independently through the explicit PE loads, vector adds
# and stores. Reads see only the previous round's committed memory.
memory = {
    (n, (2 - n % 2) * 4 * tile + i): {(n, i)}
    for n in ranks
    for i in range(0, 4 * tile, 4)
}
for _, operations in sorted(tasks.items()):
    previous = memory.copy()
    regs = {}
    for n, op in operations:
        name = op["op"]
        if name == "CALENDAR_POST_RECEIVE" and op.get("row_count"):
            assert op["row_count"] == 1 and not op.get("red_op")
            for peer in ranks:
                if int(op["routebits"], 0) >> (2 * peer) & 1:
                    for off in range(0, op["row_bytes"], 4):
                        memory[peer, op["dst_addr"] + off] = previous[
                            n, op["src_addr"] + off
                        ]
        elif name == "TLOAD":
            regs[n, op["dst"]] = [
                previous[n, op["addr"] + off] for off in range(0, op["bytes"], 4)
            ]
        elif name == "TADD":
            lhs, rhs = regs[n, op["lhs"]], regs[n, op["rhs"]]
            assert len(lhs) * 4 == op["bytes"]
            assert all(a.isdisjoint(b) for a, b in zip(lhs, rhs, strict=True))
            regs[n, op["dst"]] = [a | b for a, b in zip(lhs, rhs, strict=True)]
        elif name == "TSTORE":
            result = regs[n, op["src"]]
            assert len(result) * 4 == op["bytes"]
            for i, value in enumerate(result):
                memory[n, op["addr"] + i * 4] = value
for n in ranks:
    for i in range(0, 4 * tile, 4):
        assert memory[n, 4 * tile + i] == {(peer, i) for peer in ranks}


def run(directory, name):
    trace = Path(f"build/test-{name}.json")
    subprocess.run([*driver, directory, "--trace", trace], check=True)
    events = json.loads(trace.read_text())["traceEvents"]
    return [event for event in events if event["ph"] == "X"]


def end(event):
    return event["ts"] + event["dur"]


events = run(case, "overlap")
retire = {e["args"]["round"]: e["ts"] for e in events if e["name"] == "Retire"}
streams = defaultdict(dict)
for event in events:
    if "round" not in event["args"]:
        continue
    r = event["args"]["round"]
    name = event["name"]
    if name == "Launch" and r > 1:
        assert event["ts"] > retire[r - 1]
    if name == "Write done":
        assert end(event) <= retire[r]
    if name == "Deliver":
        streams[r, event["pid"]][name] = event

# Explicit PTO additions overlap the next tile on the same receiver.
adds = defaultdict(list)
for event in events:
    if event["name"] == "TADD":
        assert event["args"]["unit"] == "Vec"
        adds[event["pid"]].append(event["ts"])
for layer, distance in enumerate((1, 2, 4)):
    for r in range(5 * layer + 2, 5 * layer + 5):
        for n in range(0, 8, 2 * distance):
            rx = streams[r, n + 2]["Deliver"]
            assert any(rx["ts"] <= t < end(rx) for t in adds[n + 2])

serial = Path("build/serial")
serial.mkdir(exist_ok=True)
with (serial / "workload.json").open("w") as out:
    subprocess.run(
        [sys.executable, "-m", "tools.tiles", "--serial"], stdout=out, check=True
    )
with (serial / "calreg.json").open("w") as out:
    subprocess.run(
        [sys.executable, "tools/schedule.py", serial / "workload.json"],
        stdout=out,
        check=True,
    )
baseline = run(serial, "serial")


def total(trace, name):
    return sum(e["args"]["bytes"] for e in trace if e["name"] == name)


def pto_bytes(trace):
    return sum(e["args"]["instruction"]["bytes"] for e in trace if e["name"] == "TADD")


assert pto_bytes(events) == pto_bytes(baseline) == 7 * tile * 4
for name in ("Read request", "Write done"):
    assert total(events, name) == total(baseline, name) > 0
assert max(map(end, events)) < max(map(end, baseline))

# Reading the tile currently being received would break the barrier contract.
bad = Path("build/early-add.json")
stream = program["pes"][0]["instructions"]
early = next(op for op in stream if op["op"] == "TLOAD" and op["addr"] == 0x18000)
early["addr"] += tile
bad.write_text(json.dumps(program))
result = subprocess.run(
    [*driver, bad, "--calreg", case / "calreg.json"], capture_output=True
)
assert result.returncode != 0
print(
    "PASS tiled AllReduce contributors, barriers, simultaneous RX/ADD and serial comparison"
)
