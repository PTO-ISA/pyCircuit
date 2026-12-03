"""Exercise availability and four-state data at an actual raw FIFO boundary."""
from __future__ import annotations

import re
from pathlib import Path

import pytest
from test_public_emit import _cli, _native
from test_source_system_execution import _bundle, _ok, _records, _run

pytestmark = pytest.mark.system


SOURCE = """\
import pycircuit as ac

@ac.module
def buffered(send: bool, take: bool, word: ac.u8) -> tuple[ac.u1, ac.u8]:
    @ac.rule(guard=lambda: send)
    def produce() -> tuple[ac.u1, ac.u8]:
        return True, word

    @ac.rule(guard=lambda: take)
    def consume() -> ac.u1:
        return True

    valid, data = produce
    pop_ready = consume
    ready, available, head = ac.queue[ac.u8](valid, data, pop_ready, depth=2)
    return available, head


@ac.system
def Top():
    phase: ac.u8 = 0
    word: ac.u8 = ac.four_state("101xz011")
    available, head = buffered(phase == 1, phase == 3, word)

    @ac.rule
    def observe() -> None:
        ac.log("info", "queue_status", phase, available, head)

    @ac.rule
    def tick() -> None:
        phase = phase + 1
"""

@pytest.fixture
def final(tmp_path: Path) -> Path:
    source = tmp_path / "raw.py"
    source.write_text(SOURCE)
    unit = tmp_path / "unit"
    final = tmp_path / "final.hwir"
    _cli("compile", "--ir", "sac", "-c", str(source), "--source-root", str(tmp_path),
         "--package-prefix", "proof", "-o", str(unit))
    _cli("link", "--ir", "structured", "--target", "final", str(unit), "--top",
         "proof.raw.Top", "-o", str(final))
    return final


@pytest.mark.parametrize("backend", ["cpp", "verilog"])
def test_guarded_raw_queue_does_not_consume_unavailable_pin_values(
    tmp_path: Path, final: Path, backend: str
) -> None:
    binary = _bundle(final, tmp_path, backend)
    for workers in (1, 2) if backend == "cpp" else (1,):
        args = (
            ["--cycles", "5", "--workers", str(workers)] if backend == "cpp"
            else ["+cycles=5"]
        )
        rows = _records(_ok(_run([str(binary), *args])))
        result = rows[-1]
        assert result["kind"] == "result" and result["status"] == "TERMINATED"
        logs = [row for row in rows if row["kind"] == "log"]
        assert [int(row["evaluation_epoch"]) for row in logs] == list(range(10))
        assert [int(row["values"][1]["value"]) for row in logs] == (
            [0] * 4 + [1] * 4 + [0] * 2
        )
        zero = {"kind": "integer", "value": "0"}
        token = {"kind": "bits4", "width": 8, "value": "a3", "known": "e7", "z": "08"}
        assert [row["values"][2] for row in logs] == [zero] * 4 + [token] * 4 + [zero] * 2


@pytest.mark.parametrize(
    ("site", "diagnostic"),
    [
        ("fifo_ready", "FIFO pop control is missing its availability gate"),
        ("fifo_payload", "FIFO payload is missing its push availability gate"),
    ],
)
def test_final_rejects_bypassed_raw_queue_admission(
    tmp_path: Path, final: Path, site: str, diagnostic: str
) -> None:
    opt = _native() / "bin/pycircuit-opt"
    generic = _ok(_run([str(opt), str(final), "--mlir-print-op-generic"]))
    witness = next(line for line in generic.splitlines() if f'name = "{site}"' in line)
    match = re.search(
        r'^\s*(%\d+)\s*=\s*"ac.value.require"\([^,]+,\s*[^,]+,\s*([^)]+)\)',
        witness,
    )
    assert match
    admitted, always = match.groups()
    if site == "fifo_ready":
        original = '"ac.bits.select"(' + admitted + ","
        bypass = '"ac.bits.select"(' + always + ","
        assert generic.count(original) == 1
        content = generic.replace(original, bypass)
    else:
        # Keep the inner valid admission and bypass only the outer payload
        # gate. The two selected SSA results have the same physical type.
        control = re.search(
            r'^\s*(%\d+)\s*=\s*"ac.bits.select"\(' + re.escape(admitted) + r",\s*(%\d+),",
            generic, re.MULTILINE,
        )
        assert control
        gate, prior = control.groups()
        fifo = next(line for line in generic.splitlines()
                    if '"ac.instance"' in line and "callee = @pycircuit.__builtins__.fifo_local" in line)
        operands, end, rest = fifo.partition(") <{")
        assert end and operands.count(f", {gate},") == 1
        replacement = operands.replace(f", {gate},", f", {prior},") + end + rest
        content = generic.replace(fifo, replacement)
    tampered = tmp_path / "bypassed.hwir"
    tampered.write_text(content, encoding="utf-8")
    result = _run([str(opt), str(tampered), "--ac-verify-hardware"])
    assert result.returncode != 0
    assert diagnostic in result.stderr
