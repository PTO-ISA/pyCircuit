"""Check the typed import, driver compatibility and independent Node readback."""

import hashlib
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


# ndf: verifies=WSE-VER-002,WSE-VER-003
def check_node():
    sim = build / "node" / "wse-pair"

    def identity():
        return hashlib.sha256(sim.read_bytes()).hexdigest(), sim.stat().st_mtime_ns

    original = identity()
    print(f"wse-pair sha256={original[0]} mtime_ns={original[1]}")

    def run(name, ir, placement, expected, counters):
        workload = build / f"{name}.json"
        (pe,) = compile_workload(ir, placement, workload)
        raw = subprocess.check_output(
            [sys.executable, pto / "replay.py", workload, "--sim", sim]
        )
        (build / f"{name}.result.json").write_bytes(raw)
        result = json.loads(raw)
        assert identity() == original, f"{name} changed the simulator"
        assert 0 < result["cycles"] <= 80
        assert result["counts"] == [[0, 0, 0, 0], counters]
        assert [(w["addr"], w["value"]) for w in result["words"]] == expected
        print(
            f"PASS {name} load_cycles={result['load_cycles']} cycles={result['cycles']} "
            f"pcs={result['pcs']} counts={result['counts']} words={len(expected)}"
        )
        return pe["instructions"]

    # Independent FP32 bit patterns in SRAM readback order.
    low = [(64, 0x3F800000), (68, 0xC0200000), (72, 0x40500000), (76, 0x40800000)]
    high = [(80, 0x40A00000), (84, 0x40C00000), (88, 0x40E00000), (92, 0xC1000000)]
    ir = pto / "copy.pto"
    first, store, second, last = run(
        "workload", ir, pto / "copy.json", low + high, [0, 2, 0, 0]
    )
    assert first["outputs"] == store["inputs"]
    assert second["outputs"] == last["inputs"]
    assert first["outputs"] != second["outputs"]

    # Keep the IR, change only call order and notification placement.
    placement = json.loads((pto / "copy.json").read_text())
    calls = placement["pes"][0]["instructions"]
    calls.reverse()
    calls[0]["args"][1]["notify"] = {"counter": 2, "spr": 0}
    schedule = build / "rescheduled.placement.json"
    schedule.write_text(json.dumps(placement))
    run("rescheduled", ir, schedule, high + low, [0, 1, 1, 0])

    # A different function keeps two 8-byte Tiles live and stores B before A.
    args = [
        {"addr": 0, "data": [1.0, -2.5]},
        {"addr": 8, "data": [3.25, 4.0]},
        {"addr": 128, "notify": {"counter": 3, "spr": 1}},
        {"addr": 136, "notify": {"counter": 3, "spr": 1}},
    ]
    call = {"call": "copy_pair", "args": args}
    pe = {"core_id": 0, "pe_id": 0, "instructions": [call]}
    schedule = build / "paired.placement.json"
    schedule.write_text(json.dumps({"pes": [pe]}))
    expected = [
        (128, 0x40500000),
        (132, 0x40800000),
        (136, 0x3F800000),
        (140, 0xC0200000),
    ]
    run("paired", root / "verification/copy_pair.pto", schedule, expected, [0, 0, 0, 2])


if __name__ == "__main__":
    if not __debug__:
        raise RuntimeError("verification requires assertions")
    check_linx()
    check_mesh("--mesh" in sys.argv)
    check_node()
    print("PASS Linx instructions, placement and FP32 readback")
