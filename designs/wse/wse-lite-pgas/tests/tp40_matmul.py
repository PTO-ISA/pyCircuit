"""Run TP40 and follow the K contributions through actual completion events."""

import json
from pathlib import Path
import subprocess
import sys

case = Path("build/tp40_matmul")
trace = case / "trace.json"
subprocess.run([sys.executable, "workloads/tp40_matmul/generate.py"], check=True)
subprocess.run([sys.executable, "driver/pypto.py", case, "--trace", trace], check=True)
program = json.loads((case / "workload.json").read_text())
events = json.loads(trace.read_text())["traceEvents"]
puts = {
    (s["core_id"], r["request_id"]): r
    for s in program["pes"]
    for r in s["instructions"]
    if r["op"] == "DMA_PUT"
}
tiles = {}
sram = {}
notifications = {}
# Each 32x32 output tile carries one (row, k) label per 64-wide K slice.
# Disjoint union catches double counting even when the final shape is correct.
for event in sorted(
    (e for e in events if e.get("cat") in {"pto", "pypto"}),
    key=lambda e: e["ts"] + e["dur"],
):
    a = event["args"]
    n, p = a["core_id"], a["pe_id"]
    op = event["name"]
    if op == "DMA_PUT" and "slot" in a:
        put = puts.pop((n, a["request_id"]))
        assert a["bytes"] == 4096 and a["notify_offset"] == put["notify_offset"]
        dst = put["dst_core"]
        sram[dst, put["dst_offset"]] = sram[n, put["src_offset"]]
        notifications[a["notify_offset"]] = (dst, p, event["ts"] + event["dur"])
    elif op == "WAIT_FLAG":
        dst, pe, published = notifications.pop(a["offset"])
        assert (n, p) == (dst, pe) and event["ts"] + event["dur"] > published
    elif event["cat"] == "pto":
        t = tiles.setdefault((n, p), {})
        r = a["instruction"]
        if op == "TLOAD":
            if "tensor" in r:
                t[r["dst"]] = r
            else:
                t[r["dst"]] = sram[n, r["addr"]]
        elif op in ("TMATMUL", "TMATMUL_ACC"):
            left, right = t[r["lhs"]], t[r["rhs"]]
            row, k = left["origin"]
            assert row == p * 32 and k in (128 * n, 128 * n + 64)
            assert right["origin"] == [k, 0] and r["shape"] == [32, 64, 32]
            assert left["addr"] == row * 256 + (k % 128) * 2
            assert right["addr"] == 32768 + (k % 128) * 64
            acc = t[r["acc"]] if op == "TMATMUL_ACC" else set()
            assert (row, k) not in acc
            t[r["dst"]] = acc | {(row, k)}
        elif op == "TADD":
            left, right = t[r["lhs"]], t[r["rhs"]]
            assert left.isdisjoint(right) and a["unit"] == "Vec"
            t[r["dst"]] = left | right
        elif op == "TSTORE":
            assert r["bytes"] == 4096
            sram[n, r["addr"]] = t[r["src"]]

assert not puts and not notifications
for core in range(40):
    for pe in range(4):
        expected = {(pe * 32, k) for k in range(0, 5120, 64)}
        assert sram[core, 40960 + pe * 4096] == expected
print("PASS TP40: all 40 C replicas cover every K slice exactly once")
