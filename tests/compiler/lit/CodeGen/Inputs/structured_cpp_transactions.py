"""Validate the four hardware cycles and the separate fifth-cycle readback."""

import argparse
import json
from pathlib import Path

# Expected independently from examples/<name>/{bench,<name>}.py, in observation
# slot order. The top and Reader both read the same cycle-start atomic state.
SITES = {
    "sibling_aliases": (
        (
            "root",
            "bench.SiblingAliases",
            "observe_independent",
            "independent count",
            [3, 0],
            [13, 9, 13, 64],
        ),
        (
            "root/Relay/Stepper",
            "sibling_aliases.Stepper",
            "step_twice",
            "alias snapshots",
            [1, 2],
            [27, 9, 27, 73],
        ),
    ),
    "sibling_atomic": (
        (
            "root",
            "bench.SiblingAtomic",
            "advance",
            "atomic committed",
            [5, 0],
            [16, 9, 16, 79],
        ),
        (
            "root/Reader",
            "sibling_atomic.Reader",
            "observe",
            "atomic visible",
            [0, 2],
            [49, 9, 49, 55],
        ),
    ),
}
ATOMIC = [(10, 100), (13, 110), (13, 110), (16, 120), (19, 130)]


def check(name, cycles, log):
    rows = [json.loads(line) for line in log.read_text().splitlines() if line.strip()]

    def expect(where, actual, wanted):
        if actual != wanted:
            raise SystemExit(f"{log}: {where}: expected {wanted!r}, got {actual!r}")

    for k in range(cycles):
        for i, (instance, owner, rule, event, offsets, span) in enumerate(SITES[name]):
            source = owner.split(".")[0] + ".py"
            where = f"cycle {k}, slot group {i}, {instance}.{rule} ({source}:{span[0]})"
            if 2 * k + i >= len(rows):
                raise SystemExit(f"{log}: {where}: expected {event!r}, got end of file")
            row = rows[2 * k + i]
            package = "example_" + name
            definition = package + "." + owner
            values = (
                ATOMIC[k]
                if name == "sibling_atomic"
                else ((2,) if i == 0 else (3 + 2 * k, 4 + 2 * k, 4 + 2 * k))
            )
            expected = {
                "kind": "log",
                "instance": instance,
                "evaluation_epoch": str(k),
                "commit_epoch": str(k + 1),
                "registration": {"definition": definition, "ordinal": 0, "rule": rule},
                "site": {
                    "definition": definition,
                    "path": ["body", offsets[0], "body", offsets[1]],
                    "source": {"package": package, "path": source},
                    "span": span,
                },
                "spec": {
                    "event": event,
                    "level": "info",
                    "items": [
                        {"kind": "value", "ordinal": j} for j in range(len(values))
                    ],
                },
                "values": [{"kind": "integer", "value": str(x)} for x in values],
            }
            for key, wanted in expected.items():
                actual = row.get(key)
                if key in ("registration", "site") and isinstance(actual, str):
                    actual = json.loads(actual)
                expect(where + " " + key, actual, wanted)
    expect("record count including result", len(rows), cycles * 2 + 1)
    for key, wanted in {
        "kind": "result",
        "status": "TERMINATED",
        "error": None,
        "epoch_time": str(cycles),
        "reset_semantics": "strict",
    }.items():
        expect("result " + key, rows[-1].get(key, "<missing>"), wanted)
    return f"EVENTS {name} cycles={cycles} records={2 * cycles} status=TERMINATED"


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("--case", required=True, choices=SITES)
    parser.add_argument("--cycles", required=True, type=int, choices=(4, 5))
    parser.add_argument("log", type=Path)
    args = parser.parse_args()
    print(check(args.case, args.cycles, args.log))
