"""Check committed observations and token order with a one-slot reference."""

import json
import re
import sys
from pathlib import Path

expected = []
active_edges = []
tick, previous_clock, head = 0, False, None
sent = received = 3
samples = (
    "01",
    "11",
    "11",
    "00",
    "10",
    "10",
    "00",
    "10",
    "00",
    "10",
    "00",
    "10",
    "00",
    "10",
)
for epoch, sample in enumerate(samples, 1):
    clock, reset = map(int, sample)
    rising = clock and not previous_clock
    if rising and not reset:
        active_edges.append(epoch)
        if tick == 4:
            break

    present = head is not None
    ready = present and tick != 1
    data = head if present else 0
    expected += [
        (epoch, "log", "queue", [not present, 1, present, ready, data, received]),
        (epoch, "report", "receiver", [received]),
    ]
    if rising:
        if reset:
            tick, head = 0, None
            sent = received = 3
        else:
            if not present:
                head = sent
            elif ready:
                head = None
            sent, received = tick + 8, data + 9
            tick += 1
    previous_clock = clock


def known_value(value):
    if value["kind"] == "bits4":
        width = int(value["width"])
        assert int(value["known"], 16) == (1 << width) - 1, value
        assert int(value["z"], 16) == 0, value
        return int(value["value"], 16)
    assert value["kind"] in ("bool", "integer"), value
    return int(value["value"])


workers, events, diagnostics = sys.argv[1:]
actual = []
results = []
for line in Path(events).read_text().splitlines():
    if not line.startswith("{"):
        continue
    row = json.loads(line)
    if row.get("kind") in ("log", "report"):
        actual.append(
            (
                int(row["commit_epoch"]),
                row["kind"],
                row["spec"].get("event", row["spec"].get("name")),
                [known_value(value) for value in row["values"]],
            )
        )
    elif row.get("kind") == "result":
        results.append((row["status"], int(row["epoch_time"])))
assert actual == expected, (actual, expected)
assert results == [("FAILED", active_edges[-1] - 1)], results
trace = Path(diagnostics).read_text()
dispatch = [
    int(n) for n in re.findall(r"^worker batch sample=(\d+)$", trace, re.MULTILINE)
]
assert dispatch == (active_edges if int(workers) > 1 else []), dispatch
