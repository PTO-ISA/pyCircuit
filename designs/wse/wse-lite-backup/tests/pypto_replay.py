"""Exercise native DMA records, explicit PE dependencies and slot lifetime."""

import json
import subprocess
import sys
from pathlib import Path


def run(path, name):
    output = Path(f"build/test-{name}.json")
    subprocess.run(
        [sys.executable, "driver/pypto.py", path, "--trace", output], check=True
    )
    events = json.loads(output.read_text())["traceEvents"]
    names = {e["tid"]: e["args"]["name"] for e in events if e["ph"] == "M"}
    return [
        (
            e["pid"] - 2,
            names[e["tid"]],
            e["name"],
            e["ts"],
            e["ts"] + e["dur"],
            e["args"],
        )
        for e in events
        if e["ph"] == "X"
    ]


def intervals(events, core, lane, name):
    return sorted(
        (start, end)
        for n, track, op, start, end, _ in events
        if (n, track, op) == (core, lane, name)
    )


def memory(events, core, name):
    return sorted(
        (args["address"], args["bytes"])
        for n, _, op, _, _, args in events
        if n == core and op == name
    )


# PyPTO test_dma_exchange uses three 64-byte rows and one independent row.
# The native file has no waits. Its host start/finish times cannot gate the mesh.
case = Path("workloads/pypto_dma/workload.json")
program = run(case, "pypto")
submissions = []
for pe in json.loads(case.read_text())["pes"]:
    for op in pe["instructions"]:
        if op["op"] == "DMA_GET":
            entry = dict(op, core_id=pe["core_id"], pe_id=pe["pe_id"])
            del entry["op"]
            submissions.append(
                dict(entry, phase="submit", monotonic_ns=10**12 * len(submissions))
            )
capture = Path("build/pypto-capture.json")
capture.write_text(json.dumps({"dma_records": submissions}))
traffic = run(capture, "native")
for events in (program, traffic):
    assert memory(events, 2, "GET service read") == [
        (a, 64) for a in (0, 256, 512, 640)
    ]
    assert memory(events, 6, "GET write done") == [(a, 64) for a in (0, 96, 192, 320)]
    [(start_a, end_a)] = intervals(events, 6, "DMA slot 4", "DMA_GET")
    [(start_b, end_b)] = intervals(events, 6, "DMA slot 6", "DMA_GET")
    assert start_a <= start_b < end_b < end_a
    if events is program:
        # PE 2 consumes B, PE 3 consumes A. Each retains its own event.
        assert intervals(events, 6, "PE 2", "WAIT_FLAG")[-1][1] > end_b
        assert intervals(events, 6, "PE 3", "WAIT_FLAG")[-1][1] > end_a
        assert intervals(events, 6, "PE 2", "RELEASE_EVENT")[0][0] >= end_a

# Native capture mode can replace a completed request in its slot on the
# same edge. The outgoing completion must retain its own ID and notification.
replacement = dict(
    submissions[0], request_id=2**48 + 1, rows=1, dst_offset=800, notify_value=2
)
capture.write_text(json.dumps({"dma_records": [submissions[0], replacement]}))
reuse = run(capture, "reuse")
retired = [
    (start, end, args) for _, lane, _, start, end, args in reuse if lane == "DMA slot 4"
]
assert [(a["request_id"], a["notify_value"], a["bytes"]) for _, _, a in retired] == [
    (1, 1, 192),
    (2**48 + 1, 2, 64),
]
assert retired[0][1] == retired[1][0]

# Two events in the same PE. The later GET overtakes a long PUT. The first
# rendezvous can pass during DMA; the consumer still needs the notification.
events = run(Path("workloads/pypto_events/workload.json"), "pe-events")
[(begin, done)] = intervals(events, 0, "DMA slot 0", "DMA_PUT")
[first, second] = intervals(events, 0, "DMA slot 1", "DMA_GET")
assert begin < first[0] < first[1] < done
assert first[1] < second[0]
assert memory(events, 8, "PUT write done") == [(4096, 512), (4864, 512)]
ack = intervals(events, 0, "PGAS switch", "PUT ACK")[-1]
assert intervals(events, 8, "Link 8 -> 0", "PGAS response")[-1][1] == ack[0]
assert ack[1] <= done
consumer = sorted(
    (start, end, op, args["unit"])
    for core, lane, op, start, end, args in events
    if core == 8 and lane == "PE 0" and "unit" in args
)
assert [(op, unit) for _, _, op, unit in consumer] == [
    ("TLOAD", "LSU"),
    ("TLOAD", "LSU"),
    ("TADD", "Vec"),
    ("TSTORE", "LSU"),
]
assert consumer[0][0] > done
a, b = (intervals(events, n, "PE 0", "BARRIER") for n in (0, 8))
assert [end for _, end in a] == [end for _, end in b]
assert a[0][1] < done < consumer[-1][1] <= b[1][0]
print("PASS PyPTO DMA geometry, events, Sync SRAM notifications and PE rendezvous")
