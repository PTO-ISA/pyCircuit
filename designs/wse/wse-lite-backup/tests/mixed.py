"""Check slot ownership and independent progress from the shared link trace."""

import json
from pathlib import Path
import subprocess
import sys

case = Path("workloads/mixed")
trace = Path("build/mixed.json")
subprocess.run([sys.executable, "driver/pypto.py", case, "--trace", trace], check=True)
events = json.loads(trace.read_text())["traceEvents"]
names = {e["tid"]: e["args"]["name"] for e in events if e["ph"] == "M"}


def spans(track, name, core=0):
    return sorted(
        (e["ts"], e["ts"] + e["dur"])
        for e in events
        if e["ph"] == "X"
        and e["pid"] == core + 2
        and names[e["tid"]] == track
        and e["name"] == name
    )


# One 832 B transfer at 52 B per flit. A busy PGAS sender must yield
# immediately and resume on the very first free cycle.
[(start, end)] = spans("Link 0 -> 1", "Forward")
assert end - start == 16
assert spans("Calendar (planned)", "Reserved") == [(start, end)]
before, after, *_ = spans("Link 0 -> 1", "PGAS request")
assert before[1] == start and after[0] == end
assert any(a < start and b > end for a, b in spans("Link 0 -> 8", "PGAS request"))
assert spans("Link 0 -> 1", "PGAS response")
# A local send fence releases before the destination finishes committing.
[(write, visible)] = spans("Write done", "Write done", 1)
[(unused, drained)] = spans("PE 0", "CALENDAR_DRAIN_SEND")
[(unused, ready)] = spans("PE 0", "CALENDAR_WAIT_RECEIVE", 1)
assert end <= drained < visible <= ready
assert spans("PE 0", "TLOAD", 1)[-1][0] == ready
assert spans("PE 0", "TADD", 1)[0][0] > ready
print("PASS Calendar priority, concurrent output, PGAS resume and write visibility")
