"""Check both tops against the same input, independently of the decoder."""

import json
from pathlib import Path
import subprocess
import sys

target = sys.argv[1]
case = Path("workloads/pto_mixed")
streams = json.loads((case / "manifest.json").read_text())["pes"]
engine = {
    "Cube": {"TMATMUL", "TMATMUL_ACC"},
    "LSU": {"TLOAD", "TSTORE", "TMOV"},
    "Vec": {"TADD", "TADDS", "TMUL", "TMAX", "TSUB", "TDUP"},
}


def replay(core):
    trace = Path(
        f"build/test-pto-core-{core}.json"
        if core is not None
        else "build/test-pto-soc.json"
    )
    cmd = [
        sys.executable,
        "driver/pypto.py",
        case,
        "--target",
        target,
        "--trace",
        trace,
    ]
    if core is not None:
        cmd.extend(["--core-id", str(core)])
    subprocess.run(cmd, check=True)
    events = json.loads(trace.read_text())["traceEvents"]
    pto = [e for e in events if e.get("cat") == "pto"]
    expected = {}
    for s in streams:
        n, pe = s["core_id"], s["pe_id"]
        if core is not None and n != core:
            continue
        for seq, line in enumerate((case / s["trace_file"]).read_text().splitlines()):
            r = json.loads(line)
            if r["op"].startswith("T"):
                expected[n, pe, seq] = r
    for event in pto:
        a = event["args"]
        key = a["core_id"], a["pe_id"], a["seq"]
        record = expected.pop(key)
        assert record == a["instruction"]
        assert record["op"] == event["name"] and record["op"] in engine[a["unit"]]
        assert a["complete_cycle"] == event["ts"] + event["dur"] == a["start_cycle"] + 1
        if record["op"].startswith("TMATMUL"):
            assert a["shared_access"] == 1
        if a["core_id"] == 0:
            # Four PEs start together, including the two independent Cube issues.
            assert event["ts"] == a["seq"] + 1
    assert not expected
    if core is None:
        put = next(e for e in events if e["name"] == "DMA_PUT" and "slot" in e["args"])
        load = next(e for e in pto if e["args"]["core_id"] == 8)
        assert load["ts"] > put["ts"] + put["dur"]


if target == "core":
    replay(0)
    replay(8)
else:
    replay(None)
print("PASS four PE streams, unit selection, operand preservation and completion")
