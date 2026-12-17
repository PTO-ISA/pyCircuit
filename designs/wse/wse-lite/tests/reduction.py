"""Check contributor coverage without storing payloads in the timing model."""

import json
from pathlib import Path


def check_contributors(case, participants, inputs):
    # Each token denotes one rank's 256-byte input. No rank may count twice.
    memory = {(n, addr): {n} for n, addr in inputs.items()}
    rounds = {}
    for line in Path(f"workloads/{case}/workload.tsv").read_text().splitlines():
        if fields := line.partition("#")[0].split():
            rnd, node, *task = (int(x, 0) for x in fields)
            rounds.setdefault(rnd, {})[node] = task

    for tasks in rounds.values():
        previous = memory.copy()
        for node, task in tasks.items():
            _, op, _, _, route, src, dst, rows, size, *_ = task
            if not rows:
                continue
            assert (rows, size) == (1, 256)
            incoming = previous[node, src]
            for n in range(participants):
                if not (route >> (2 * n)) & 1:
                    continue
                if op:
                    base, _, local_addr = tasks[n][-3:]
                    local = previous[n, local_addr + (dst - base)]
                    assert op == 1 and local.isdisjoint(incoming)
                    memory[n, dst] = local | incoming
                else:
                    memory[n, dst] = incoming
    assert all(memory[n, 256] == set(inputs) for n in range(participants))


check_contributors("allreduce", 8, {n: 0x1000 if n % 2 else 0x2000 for n in range(8)})
check_contributors("broadcast", 40, {0: 0})

# A 256-byte vector occupies five consecutive flits, including a 48-byte tail.
events = json.loads(Path("build/test-allreduce.json").read_text())["traceEvents"]
streams = {}
retire = {}
for event in events:
    if event["ph"] != "X":
        continue
    phase = event["args"]["round"]
    name = event["name"]
    if name == "Retire":
        retire[phase] = event["ts"]
    if name in (
        "Deliver",
        "Read request",
        "Reduce input",
        "Write request",
        "Write done",
    ):
        streams.setdefault((phase, event["pid"]), {})[name] = event

for phase, pairs in enumerate((4, 2, 1), 1):
    sinks = [s for (r, _), s in streams.items() if r == phase and "Deliver" in s]
    assert len(sinks) == pairs
    local, result = {1: (0x2000, 0x3000), 2: (0x3000, 0x4000), 3: (0x4000, 0x5000)}[
        phase
    ]
    for sink in sinks:
        start = sink["Deliver"]["ts"]
        for name, delay, address in (
            ("Read request", 1, local),
            ("Reduce input", 2, local),
            ("Write request", 6, result),
            ("Write done", 7, result),
        ):
            event = sink[name]
            assert event["ts"] == start + delay and event["dur"] == 5
            assert event["args"]["bytes"] == 256
            assert event["args"]["address"] == address
        assert start + 7 + 5 <= retire[phase]
assert len(retire) == 4
assert not any("Reduce input" in s for (r, _), s in streams.items() if r == 4)
print("PASS AllReduce and Broadcast coverage, streaming reduction and drain")
