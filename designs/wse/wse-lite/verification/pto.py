"""Check the typed import, driver compatibility and independent Node readback."""

import json
import os
import subprocess
import sys
from pathlib import Path

root = Path(__file__).resolve().parents[1]
pto = root / "pto"
fixtures = Path(os.environ["PTOAS_ROOT"]) / "test/lit/pto/linx"
build = Path(sys.argv[1]).resolve()
importer = build / "linx-import"


def compile_workload(ir, placement, output):
    subprocess.run(
        [
            sys.executable,
            pto / "driver.py",
            ir,
            placement,
            "--importer",
            importer,
            "-o",
            output,
        ],
        check=True,
    )
    return json.loads(output.read_text())["pes"]


# ndf: verifies=WSE-VER-002
def check_linx():
    (pe,) = compile_workload(
        fixtures / "matmul.pto", pto / "matmul.json", build / "matmul.json"
    )
    assert (pe["core_id"], pe["pe_id"]) == (39, 0)
    a, b, mm, store = pe["instructions"]
    assert [i["op"] for i in (a, b, mm, store)] == [
        "TLOAD",
        "TLOAD",
        "TMATMUL",
        "TSTORE",
    ]
    assert mm["inputs"] == a["outputs"] + b["outputs"]
    assert [t["layout"] for t in mm["inputs"]] == ["m16", "n8"]
    assert store["inputs"] == mm["outputs"]
    assert store["shape"] == [16, 8] and store["stride"] == 64
    assert (store["addr"], store["bytes"]) == (768, 512)
    softmax = json.loads(subprocess.check_output([importer, fixtures / "softmax.pto"]))[
        "softmax_tail"
    ]
    assert softmax["args"] == [[7, 13], [7, 13]]
    assert [op["op"] for op in softmax["ops"]] == [
        "linx.tload",
        "linx.trowmax",
        "linx.trowexpandsub",
        "linx.texp",
        "linx.trowsum",
        "linx.trowexpanddiv",
        "linx.tstore",
    ]
    bad = subprocess.run(
        [importer, fixtures / "shape-mismatch.pto"], capture_output=True
    )
    assert bad.returncode != 0 and not bad.stdout


# ndf: verifies=WSE-VER-002
def check_mesh(run_mesh):
    # The existing 5x8 driver accepts ordered PE streams. It models issue only.
    placement = build / "placement.json"
    call = {"call": "vadd", "args": [{"addr": i * 8192} for i in range(3)]}
    streams = [{"core_id": i, "pe_id": 0, "instructions": [call]} for i in range(40)]
    placement.write_text(json.dumps({"pes": streams}))
    output = build / "vadd.json"
    pes = compile_workload(fixtures / "vadd.pto", placement, output)
    assert [p["core_id"] for p in pes] == list(range(40))
    for pe in pes:
        assert [op["op"] for op in pe["instructions"]] == [
            "TLOAD",
            "TLOAD",
            "TADD",
            "TSTORE",
        ]
    if run_mesh:
        trace = build / "vadd.trace.json"
        driver = root.parent / "wse-lite-backup/driver/pypto.py"
        subprocess.run([sys.executable, driver, output, "--trace", trace], check=True)
        events = json.loads(trace.read_text())["traceEvents"]
        expected = {
            (p["core_id"], p["pe_id"], seq): op
            for p in pes
            for seq, op in enumerate(p["instructions"])
        }
        for event in events:
            if event.get("cat") == "pto":
                args = event["args"]
                key = (args["core_id"], args["pe_id"], args["seq"])
                assert expected.pop(key) == args["instruction"]
        assert not expected


# ndf: verifies=WSE-VER-002
def check_node():
    copy = json.loads((build / "workload.json").read_text())
    first, store, second, last = copy["pes"][0]["instructions"]
    assert first["outputs"] == store["inputs"]
    assert second["outputs"] == last["inputs"]
    assert first["outputs"] != second["outputs"]
    # Independent FP32 bit patterns for copy.json. Inspect rising samples.
    expected = [
        0x3F800000,
        0xC0200000,
        0x40500000,
        0x40800000,
        0x40A00000,
        0x40C00000,
        0x40E00000,
        0xC1000000,
    ]
    seen = []
    counts = []
    path = build / "node/system-verification/serial.stdout"
    for line in path.read_text().splitlines():
        if not line.startswith("{"):
            continue
        event = json.loads(line)
        if event.get("kind") != "log" or not int(event["evaluation_epoch"]) % 2:
            continue
        values = tuple(int(x["value"]) for x in event["values"])
        if event["spec"]["event"] == "PTO word":
            seen.append(values)
        elif event["spec"]["event"] == "PTO complete":
            counts.append(values)
    assert counts == [(0, 2, 0, 0)]
    assert seen == [(64 + 4 * i, value) for i, value in enumerate(expected)]


if __name__ == "__main__":
    if not __debug__:
        raise RuntimeError("verification requires assertions")
    check_linx()
    check_mesh("--mesh" in sys.argv)
    check_node()
    print("PASS Linx instructions, placement and FP32 readback")
