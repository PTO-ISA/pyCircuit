"""A callable's private lexical exports retain availability across instances."""

from __future__ import annotations

import hashlib
import json
import shutil

import pytest
from test_source_system_execution import (
    FIXTURE,
    _bundle,
    _cli,
    _compile,
    _ok,
    _records,
    _run,
)

pytestmark = pytest.mark.system


def test_private_captured_payload_stalls_outer_rule_but_unused_input_does_not(tmp_path):
    source = tmp_path / "captured validity sources"
    source.mkdir()
    for filename in ("output_validity_provider.py", "captured_validity_bench.py"):
        shutil.copy2(FIXTURE / filename, source)
    provider, consumer = tmp_path / "provider", tmp_path / "consumer"
    _ok(_compile(source, "output_validity_provider.py", provider))
    receipt = json.loads((provider / "unit.json").read_text())
    body = provider / receipt["files"]["body"]
    hidden = tmp_path / "hidden-body.ac"
    (source / "output_validity_provider.py").unlink()
    body.rename(hidden)
    try:
        _ok(_compile(source, "captured_validity_bench.py", consumer, [provider]))
    finally:
        hidden.rename(body)
    package = tmp_path / "captured-validity-gfir"
    final = tmp_path / "captured-validity.ac"
    _ok(
        _cli(
            "link",
            str(provider),
            str(consumer),
            "--top",
            "checks.captured_validity_bench.ExerciseCapturedValidity",
            "--target",
            "gfir",
            "-o",
            str(package),
        )
    )
    _ok(
        _cli("link", "--from-gfir", str(package), "--target", "final", "-o", str(final))
    )
    assembly = final.read_text(encoding="utf-8")
    assert "ac.output_validity" in assembly and '"ac.value.require"' in assembly
    digest = hashlib.sha256(final.read_bytes()).hexdigest()
    transcripts = []
    for target in ("cpp", "verilog"):
        target_root = tmp_path / target
        target_root.mkdir()
        binary = _bundle(final, target_root, target)
        for workers in (1, 2) if target == "cpp" else (1,):
            args = (
                ["--cycles", "4", "--workers", str(workers)]
                if target == "cpp"
                else ["+cycles=4"]
            )
            records = _records(_ok(_run([str(binary), *args], timeout=30)))
            expected = {
                "captured payload": [(0, (1,)), (2, (3,)), (3, (4,))],
                "captured state": [(0, (0, 7)), (1, (1, 9)), (2, (2, 9)), (3, (3, 11))],
            }
            for name, samples in expected.items():
                events = [
                    row
                    for row in records
                    if row["kind"] == "log" and row["spec"]["event"] == name
                ]
                assert [
                    (
                        int(row["evaluation_epoch"]),
                        tuple(int(v["value"]) for v in row["values"]),
                    )
                    for row in events
                ] == [
                    (2 * cycle + edge, values)
                    for cycle, values in samples
                    for edge in (0, 1)
                ]
                assert all(
                    int(row["commit_epoch"]) == int(row["evaluation_epoch"]) + 1
                    for row in events
                )
                for row in events:
                    identity = json.loads(row["site"])
                    assert len(identity["invocation"]) == (
                        1 if name == "captured payload" else 0
                    )
            transcripts.append([row for row in records if row["kind"] != "result"])
    assert transcripts[0] == transcripts[1] == transcripts[2]
    assert hashlib.sha256(final.read_bytes()).hexdigest() == digest


@pytest.mark.parametrize("target", ("cpp", "verilog"))
def test_selected_capture_requires_only_the_active_data(tmp_path, target):
    source = tmp_path / "source"
    source.mkdir()
    (source / "selection.py").write_text(
        """import pycircuit as ac

@ac.module
def Producer(enabled: ac.u1, payload: ac.u16) -> ac.u16:
    @ac.rule(guard=lambda: enabled)
    def produce() -> ac.u16:
        return payload

    return produce

@ac.system
def Exercise():
    phase: ac.u8 = 0
    payload: ac.u16 = 0x1234
    memory = Producer(phase > 1, payload)
    alternate = Producer(phase == 3, payload)

    @ac.rule
    def consume() -> None:
        selected: ac.u16 = 0
        if phase != 0:
            narrow: ac.u16 = memory[0:8]
            selected = memory if phase == 3 else narrow
            selected = alternate if phase == 3 else selected
        ac.log("info", "selected", phase, selected)

    @ac.rule
    def tick() -> None:
        phase = phase + 1
"""
    )
    unit = tmp_path / "unit"
    gfir = tmp_path / "selection.gfir"
    final = tmp_path / "selection.ac"
    _ok(_compile(source, "selection.py", unit))
    _ok(
        _cli(
            "link",
            str(unit),
            "--top",
            "checks.selection.Exercise",
            "--target",
            "gfir",
            "-o",
            str(gfir),
        )
    )
    _ok(_cli("link", "--from-gfir", str(gfir), "--target", "final", "-o", str(final)))
    binary = _bundle(final, tmp_path, target)
    args = ["--cycles", "4", "--workers", "1"] if target == "cpp" else ["+cycles=4"]
    records = _records(_ok(_run([str(binary), *args], timeout=30)))
    observed = [
        (
            int(row["evaluation_epoch"]),
            tuple(int(value["value"]) for value in row["values"]),
        )
        for row in records
        if row["kind"] == "log" and row["spec"]["event"] == "selected"
    ]
    expected = [
        (2 * phase + edge, (phase, data))
        for phase, data in ((0, 0), (2, 0x34), (3, 0x1234))
        for edge in (0, 1)
    ]
    assert observed == expected
