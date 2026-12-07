"""Public Structured linking preserves lexical actuals and field dependencies."""

from __future__ import annotations

import os
import shutil
import subprocess
from pathlib import Path

import pytest
from test_public_emit import ROOT, _cli

pytestmark = pytest.mark.system

SOURCE = """\
import pycircuit as ac


@ac.struct
class Pair:
    earlier: ac.u8
    field: ac.u8


@ac.module
def combine(later: ac.u8, local: ac.u8) -> ac.u8:
    return later ^ local


@ac.module
def output_pair(earlier: ac.u8, data: ac.u8) -> Pair:
    return Pair(earlier=earlier, field=data)


@ac.module
def named_combine(later: ac.u8, local: ac.u8) -> {"data": ac.u8}:
    return {"data": later ^ local}


@ac.module
def named_pair(earlier: ac.u8, data: ac.u8) -> {"value": Pair}:
    return {"value": Pair(earlier=earlier, field=data)}


@ac.module
def Top(first: ac.u8, second: ac.u8) -> tuple[ac.u8, ac.u8]:
"""

REBOUND_LOCAL = """\
    x = first
    a = combine(b.field, x)
    x = second
    b = output_pair(a, x)
    return a, b.field
"""

SEPARATE_PINS = """\
    x = first
    a = named_combine()
    a(later=b.value.field, local=x)
    x = second
    b = named_pair()
    b(earlier=a.data, data=x)
    return a.data, b.value.field
"""

CPP_DRIVER = """\
#include "sources/forward/lexical.hpp"
#include <iostream>
int main() {
  using Byte = gfsim::wire<gfsim::Bits<8>>;
  forward::lexical::Top dut("top");
  dut.first = Byte::known(gfsim::Bits<8>{0x37});
  dut.second = Byte::known(gfsim::Bits<8>{0x51});
  dut.Work();
  auto result0 = dut.result_0.packed();
  auto result1 = dut.result_1.packed();
  if (result0.knownMask().value() != 0xff || result1.knownMask().value() != 0xff ||
      result0.value().value() != 0x66 || result1.value().value() != 0x51)
    return 1;
  std::cout << "66 51\\n";
}
"""

RTL_DRIVER = """\
module tb;
  logic [7:0] first = 8'h37, second = 8'h51;
  wire [7:0] result_0, result_1;
  pyc_root dut(.*);
  initial begin
    #1;
    if (result_0 !== 8'h66 || result_1 !== 8'h51)
      $fatal(1, "unexpected output %h %h", result_0, result_1);
    $display("%h %h", result_0, result_1);
    $finish;
  end
endmodule
"""


def _compile(root: Path, body: str, *, error: str | None = None) -> Path:
    source = root / "lexical.py"
    source.write_text(SOURCE + body, encoding="utf-8")
    unit = root / "unit"
    result = _cli(
        "compile",
        "--ir",
        "sac",
        "-c",
        str(source),
        "--source-root",
        str(root),
        "--package-prefix",
        "forward",
        "-o",
        str(unit),
        expected=int(error is not None),
    )
    if error is not None:
        assert error in result.stderr
        assert not unit.exists()
    return unit


def _link(unit: Path, *, error: str | None = None) -> Path:
    final = unit.parent / "final.hwir"
    result = _cli(
        "link",
        "--ir",
        "structured",
        "--target",
        "final",
        str(unit),
        "--top",
        "forward.lexical.Top",
        "-o",
        str(final),
        expected=int(error is not None),
    )
    if error is not None:
        assert error in result.stderr
        assert not final.exists()
    return final


def _run(*command: str | Path) -> str:
    result = subprocess.run(
        command, capture_output=True, text=True, check=False, timeout=180
    )
    assert result.returncode == 0, result.stdout + result.stderr
    return result.stdout


@pytest.fixture(params=[REBOUND_LOCAL, SEPARATE_PINS], ids=["direct", "separate-pins"])
def forward_final(tmp_path: Path, request: pytest.FixtureRequest) -> Path:
    return _link(_compile(tmp_path, request.param))


def test_direct_forward_field_uses_call_site_binding(forward_final: Path) -> None:
    work = forward_final.parent
    generated = work / "cpp"
    _cli("emit", str(forward_final), "--target", "cpp", "-o", str(generated))
    driver = work / "driver.cpp"
    driver.write_text(CPP_DRIVER, encoding="utf-8")
    runner = work / "driver"
    _run(
        os.environ.get("CXX", "c++"),
        "-std=c++20",
        "-pthread",
        "-I",
        ROOT / "include",
        "-I",
        generated,
        driver,
        generated / "sources/forward/lexical.cpp",
        "-o",
        runner,
    )
    assert _run(runner).splitlines() == ["66 51"]


def test_direct_forward_field_is_acyclic_in_verilog(forward_final: Path) -> None:
    work = forward_final.parent
    generated = work / "verilog"
    _cli("emit", str(forward_final), "--target", "verilog", "-o", str(generated))
    if not (shutil.which("iverilog") and shutil.which("vvp")):
        pytest.skip("Icarus Verilog is unavailable")
    driver = work / "driver.sv"
    driver.write_text(RTL_DRIVER, encoding="utf-8")
    runner = work / "driver.vvp"
    _run(
        "iverilog",
        "-g2012",
        "-s",
        "tb",
        "-o",
        runner,
        generated / "design_top.sv",
        generated / "sources/forward/lexical.v",
        driver,
    )
    assert _run("vvp", runner).splitlines()[0] == "66 51"


def test_direct_forward_value_reports_real_combinational_cycle(tmp_path: Path) -> None:
    source = REBOUND_LOCAL.replace("output_pair(a, x)", "output_pair(x, a)")
    _link(_compile(tmp_path, source), error="cycle")


@pytest.mark.parametrize(
    ("source", "diagnostic"),
    [
        (
            REBOUND_LOCAL.replace(
                "return a, b.field", "b = output_pair(a, first)\n    return a, b.field"
            ),
            "ambiguous forward graph result 'b'",
        ),
        (
            REBOUND_LOCAL.replace("    x = first\n", "", 1),
            "unknown hardware value 'x'",
        ),
        (
            REBOUND_LOCAL.replace("combine(b.field, x)", "combine(z, x)").replace(
                "    return a, b.field", "    z = b.field\n    return a, b.field"
            ),
            "unknown hardware value 'z'",
        ),
    ],
)
def test_direct_forward_roots_require_unambiguous_graph_results(
    tmp_path: Path, source: str, diagnostic: str
) -> None:
    _compile(tmp_path, source, error=diagnostic)


RAW_QUEUE = """\
import pycircuit as ac


@ac.module
def take_pin(take: ac.u1) -> ac.u1:
    return take


@ac.module
def buffered(valid: ac.u1, first: ac.u8, second: ac.u8,
             take: ac.u1) -> tuple[ac.u1, ac.u8]:
    local = first
    ready, available, head = ac.queue[ac.u8](valid, local, downstream, depth=1)
    local = second
    downstream = take_pin(take)
    return available, head


@ac.system
def Top():
    first: ac.u8 = 17
    second: ac.u8 = 99
    available, head = buffered(True, first, second, False)

    @ac.rule
    def observe() -> None:
        if available:
            ac.log("info", "lexical_queue_head", head)
"""


@pytest.mark.parametrize("backend", ["cpp", "verilog"])
def test_raw_queue_pins_use_call_site_binding(tmp_path: Path, backend: str) -> None:
    from test_source_system_execution import _bundle, _records

    source = tmp_path / "lexical.py"
    source.write_text(RAW_QUEUE, encoding="utf-8")
    unit = tmp_path / "unit"
    _cli(
        "compile",
        "--ir",
        "sac",
        "-c",
        str(source),
        "--source-root",
        str(tmp_path),
        "--package-prefix",
        "forward",
        "-o",
        str(unit),
    )
    final = _link(unit)
    binary = _bundle(final, tmp_path, backend)
    options = ["--cycles", "3"] if backend == "cpp" else ["+cycles=3"]
    records = _records(_run(binary, *options))
    assert records[-1]["kind"] == "result"
    assert records[-1]["status"] == "TERMINATED"
    heads = [
        int(row["values"][0]["value"])
        for row in records
        if row["kind"] == "log" and row["spec"]["event"] == "lexical_queue_head"
    ]
    assert heads == [17, 17, 17, 17]
