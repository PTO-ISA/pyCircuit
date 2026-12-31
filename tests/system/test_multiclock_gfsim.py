"""Separate source units execute on exact domain edges and exchange FIFO data."""

from __future__ import annotations

import json
import os
import shutil
import sys
from fractions import Fraction
from pathlib import Path

import pytest
from pycircuit._native_verify import native_helper
from test_source_system_execution import ROOT, _compile, _ok, _records, _run

pytestmark = pytest.mark.system

RATES = (1_650_000_000, 2_000_000_000)


def _link(tmp_path: Path, provider: str, bench: str):
    source = tmp_path / "source"
    source.mkdir()
    (source / "provider.py").write_text(provider)
    (source / "bench.py").write_text(bench)
    units = [tmp_path / name for name in ("provider", "bench")]
    _ok(_compile(source, "provider.py", units[0]))
    # Consumers must compile from the published interface alone.
    (source / "provider.py").unlink()
    receipt = json.loads((units[0] / "unit.json").read_text())
    body = units[0] / receipt["files"]["body"]
    hidden = tmp_path / "provider-body.acir"
    body.rename(hidden)
    try:
        _ok(_compile(source, "bench.py", units[1], [units[0]]))
    finally:
        hidden.rename(body)
    arguments = [str(native_helper("design"))]
    for unit in units:
        files = json.loads((unit / "unit.json").read_text())["files"]
        arguments += ["--body", str(unit / files["body"])]
        arguments += ["--header", str(unit / files["interface"])]
    output = tmp_path / "linked"
    arguments += ["--top", "checks.bench.Bench", "--preserve-hierarchy"]
    arguments += ["--output", str(output)]
    return _run(arguments), output / "design.gfir.mlir"


def _simulate(tmp_path: Path, provider: str, bench: str, epochs: int):
    result, gfir = _link(tmp_path, provider, bench)
    _ok(result)
    bundle = tmp_path / "model.json"
    emit = [str(native_helper("emit")), str(gfir)]
    emit += ["--input-stage", "gfir", "--target", "cpp"]
    bundle.write_text(_ok(_run(emit)))
    compiler = os.environ.get("CXX") or shutil.which("c++")
    assert compiler, "a C++20 compiler is required"
    prefix = native_helper("design").resolve().parent.parent
    runtime = next(
        path
        for folder in ("runtime", "lib", "lib64")
        if (path := prefix / folder / "libpyc6_runtime.a").is_file()
    )
    include = (
        ROOT / "include" if runtime.parent.name == "runtime" else prefix / "include"
    )
    script = ROOT / "tests/compiler/lit/CodeGen/Inputs/structured_cpp_run.py"
    arguments = [sys.executable, str(script), "--cxx", compiler]
    for option, value in {
        "include": include,
        "runtime": runtime,
        "dir": tmp_path / "generated",
        "json": bundle,
        "cycles": epochs,
    }.items():
        arguments += [f"--{option}", str(value)]
    output = _ok(_run(arguments, timeout=180))
    return [row for row in _records(output) if row["kind"] == "log"]


def _times(epochs: int):
    # Form the union of the two rational edge sequences independently of DUT.
    return sorted({Fraction(edge, rate) for rate in RATES for edge in range(epochs)})[
        :epochs
    ]


def _values(row):
    return tuple(int(value["value"]) for value in row["values"])


def _fifo_edges(source_rate, destination_rate):
    """Derive acceptance times from capacity and the two-stage CDC contract."""
    pushes, pops = [], []
    for value in range(8):
        # Local release is published on edge one. Later slots are freed by
        # pop[n - depth]. Two future sampling edges precede the next Work.
        remote = 1 if value < 2 else pops[value - 2]
        credit = remote * source_rate // destination_rate + 3
        push = max(pushes[-1] + 1 if pushes else 0, credit)
        visible = push * destination_rate // source_rate + 3
        earliest = max(24, pops[-1] + 4 if pops else 0, visible)
        pushes.append(push)
        pops.append((earliest + 3) // 4 * 4)
    return pushes, pops


CLOCKS = """@ac.system(clocks={"core": 1650000000, "noc": 2000000000})
def Bench():
    core = ac.domain(clock="core")
    noc = ac.domain(clock="noc")
"""


COUNTERS = """import pycircuit as ac

@ac.module
def Counter(tag: ac.u8) -> ac.u8:
    count: ac.u8 = 0
    @ac.rule
    def advance() -> None:
        ac.log("info", "count", tag, count)
        count = count + 1
    return count

@ac.module
def Lane(tag: ac.u8) -> None:
    counter = Counter(tag)
"""


def test_clock_instances_and_inherited_children_follow_independent_edges(tmp_path):
    bench = (
        "import pycircuit as ac\nfrom checks.provider import Lane\n\n"
        + CLOCKS
        + "    Lane(0, domain=core)\n    Lane(1, domain=noc)\n"
    )
    epochs = 100
    rows = _simulate(tmp_path, COUNTERS, bench, epochs)
    actual = sorted((int(row["evaluation_epoch"]), *_values(row)) for row in rows)
    expected = [
        (epoch, tag, int(time * rate))
        for epoch, time in enumerate(_times(epochs))
        for tag, rate in enumerate(RATES)
        if (time * rate).denominator == 1
    ]
    assert actual == sorted(expected)


def test_async_fifos_transfer_both_directions_with_backpressure(tmp_path):
    provider = """import pycircuit as ac

@ac.module
def Peer(tag: ac.u8, outgoing: ac.AsyncFIFO[ac.u8], incoming: ac.AsyncFIFO[ac.u8]) -> None:
    cycle: ac.u8 = 0
    sent: ac.u8 = 0
    received: ac.u8 = 0

    @ac.rule
    def send() -> None:
        if sent < 8:
            outgoing.push(sent)
            ac.log("info", "sent", tag, cycle, sent)
            sent = sent + 1

    @ac.rule
    def receive() -> None:
        if cycle >= 24 and (cycle & 3) == 0:
            value = incoming.pop()
            assert value == received
            ac.log("info", "received", tag, cycle, value)
            received = received + 1

    @ac.rule
    def advance() -> None:
        cycle = cycle + 1
"""
    bench = (
        "import pycircuit as ac\nfrom checks.provider import Peer\n\n"
        + CLOCKS
        + """    tx = ac.AsyncFIFO[ac.u8](depth=2)
    rx = ac.AsyncFIFO[ac.u8](depth=2)
    Peer(0, tx, rx, domain=core)
    Peer(1, rx, tx, domain=noc)
"""
    )
    rows = _simulate(tmp_path, provider, bench, 240)
    for tag in (0, 1):
        pushes, pops = _fifo_edges(RATES[tag], RATES[1 - tag])
        for event, peer, edges in (("sent", tag, pushes), ("received", 1 - tag, pops)):
            actual = [
                _values(row)[1:]
                for row in rows
                if row["spec"]["event"] == event and _values(row)[0] == peer
            ]
            assert actual == [(edge, value) for value, edge in enumerate(edges)]


def test_ordinary_data_connection_cannot_cross_clock_domains(tmp_path):
    bench = (
        "import pycircuit as ac\nfrom checks.provider import Counter\n\n"
        + CLOCKS
        + "    value = Counter(0, domain=core)\n    sink = Counter(value, domain=noc)\n"
    )
    result, _ = _link(tmp_path, COUNTERS, bench)
    assert result.returncode != 0
    assert "domain" in result.stderr.lower()
