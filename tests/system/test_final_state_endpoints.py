"""Verify the native final and Structured GFIR storage boundaries."""

from pathlib import Path

import pytest
from test_anchor_state_reset import STRUCTURED_ASYNC_REG
from test_source_system_execution import _install, _ok, _run

pytestmark = pytest.mark.system

REGISTER = """
!bit = !ac.bits<1>
!word = !ac.bits<9>
!T = !ac.type_param<@pycircuit.__builtins__.dffe_policy, "T">
#owner = {package = "reset_value", path = "fixture.py"}
#occ = {site = {definition = @reset_value.fixture.Held, ast_path = []}, expansion = []}
module attributes {ac.stage = "final", ac.source_units = [#owner]} {
  "ac.module.import"() {
    sym_name = "pycircuit.__builtins__.dffe_policy", ac.register_contract = 3 : i64,
    source_owner = {package = "pycircuit", path = "__builtins__.py"},
    primitive_kind = "dffe", semantic_kind = "hardware", parameters = [], type_parameters = ["T"],
    function_type = (!bit, !bit, !bit, !T, !T, !T) -> !T,
    input_names = ["clk", "rst", "en", "d", "init", "reset_value"], output_names = ["q"],
    dependency_summary = [{output = {port = 0 : i64, path = []}, inputs = []}]
  } : () -> ()
  "ac.module"() ({
  ^bb0(%en: !bit, %d: !word, %clk: !bit, %rst: !bit):
    %init = "ac.bits.constant"() {value = #ac.math_int<5>} : () -> !word
    %zero = "ac.bits.constant"() {value = #ac.math_int<0>} : () -> !word
    %q = "ac.instance"(%clk, %rst, %en, %d, %init, %zero) {
      callee = @pycircuit.__builtins__.dffe_policy, occurrence = #occ,
      instance_name = "reg", parameters = [], type_arguments = [!word],
      init_kind = "explicit", edge = "posedge", reset_kind = "async", reset_polarity = "high"
    } : (!bit, !bit, !bit, !word, !word, !word) -> !word
    "ac.yield"(%q) : (!word) -> ()
  }) {sym_name = "reset_value.fixture.Held", source_owner = #owner, parameters = [],
      type_parameters = [], function_type = (!bit, !word, !bit, !bit) -> !word,
      input_names = ["en", "d", "pyc_clk", "pyc_rst"], output_names = ["q"],
      ac.domain_params = ["D"], ac.default_domain = "D", ac.domain_clock_inputs = {D = 2 : i32},
      ac.domain_inputs = {clock = 2 : i64, reset = 3 : i64}} : () -> ()
  "ac.system"() {entry = {callee = @reset_value.fixture.Held, parameters = [], type_arguments = []}, domain = "default"} : () -> ()
}
"""

CLOCK_TABLE = """    %low = "ac.bits.constant"() {value = #ac.math_int<0>} : () -> !bit
    %levels = "ac.table.create"(%clk, %clk) : (!bit, !bit) -> !clocks
    %selected = "ac.table.read"(%levels, %low) : (!clocks, !bit) -> !bit
    %q = "ac.instance"(%selected,"""

ROUTED_CDC_IMPORT = """
  "ac.module.import"() {
    sym_name = "pycircuit.__builtins__.async_reg", source_owner = {package = "pycircuit", path = "__builtins__.py"},
    parameters = [], type_parameters = [], function_type = (!b, !b, !b, !b) -> !b,
    input_names = ["source_clock", "target_clock", "whole_reset", "input"], output_names = ["output"],
    semantic_kind = "hardware", primitive_kind = "async_reg",
    dependency_summary = [{output = {port = 0 : i64, path = []}, inputs = []}]
  } : () -> ()
"""


def _native(name):
    tools_dir = _install() / "bin"
    tool = tools_dir / name
    return str(tool if tool.is_file() else tool.with_suffix(".exe"))


def _input(tmp_path: Path, name: str, assembly: str) -> str:
    path = tmp_path / name
    path.write_text(assembly, encoding="utf-8")
    return str(path)


@pytest.mark.parametrize("static_operand", ["%init", "%zero"], ids=["initial", "reset"])
def test_physical_register_projection_requires_closed_initializer(
    tmp_path: Path, static_operand: str
) -> None:
    optimizer, emitter = _native("pycircuit-opt"), _native("pycircuit-emit")
    flags = ("--target", "verilog", "--rtl-mode", "physical", "--format", "source")
    original = _input(tmp_path, "static.mlir", REGISTER)
    assert "module" in _ok(_run([emitter, original, *flags]))
    dynamic = REGISTER.replace(f", {static_operand}", ", %d", 1)
    assert dynamic != REGISTER
    # Both forms are valid native hardware. Only physical projection needs a
    # closed value for the reset or initialization equation it emits.
    changed = _input(tmp_path, "dynamic.mlir", dynamic)
    _ok(_run([optimizer, changed, "--ac-verify-hardware"]))
    failed = _run([emitter, changed, *flags])
    assert failed.returncode != 0
    assert (
        "state initializer requires a closed static literal/constructor DAG" in failed.stderr
    )


def test_equal_clock_table_lanes_still_require_a_constant_index(tmp_path: Path) -> None:
    optimizer = _native("pycircuit-opt")
    clocks = (
        '!clocks = !ac.table<[#ac.static_expr<{kind = "literal", value = '
        '{kind = "integer", value = #ac.math_int<2>}}>], !bit>'
    )
    assembly = REGISTER.replace("!T = ", f"{clocks}\n!T = ").replace(
        '    %q = "ac.instance"(%clk,', CLOCK_TABLE
    )
    good = _input(tmp_path, "constant-index.mlir", assembly)
    _ok(_run([optimizer, good, "--ac-verify-hardware"]))
    invalid = _input(
        tmp_path, "dynamic-index.mlir", assembly.replace("%levels, %low)", "%levels, %en)")
    )
    result = _run([optimizer, invalid, "--ac-verify-hardware"])
    assert result.returncode != 0
    assert "clock table read requires a known in-range constant index" in result.stderr


def test_structured_cdc_checks_domains_and_never_exports_a_routed_import(
    tmp_path: Path,
) -> None:
    optimizer = _native("pycircuit-opt")
    original = _input(tmp_path, "cdc.mlir", STRUCTURED_ASYNC_REG)
    lowered = _ok(_run([optimizer, original, "--gfir-to-hwir"]))
    assert '"ac.cdc.refinement"' in lowered
    assert "pycircuit.__builtins__.async_reg" not in lowered
    assert "pycircuit.__builtins__.async_fifo" not in lowered
    wrong_domain = STRUCTURED_ASYNC_REG.replace('source_domain = "W"', 'source_domain = "X"')
    mixed_form = STRUCTURED_ASYNC_REG.replace(
        "  gfir.module", ROUTED_CDC_IMPORT + "  gfir.module", 1
    )
    for name, assembly, diagnostic in (
        ("wrong-domain", wrong_domain, "pins must match their declared domain inputs"),
        ("routed-import", mixed_form, "only explicit storage declarations are allowed"),
    ):
        assert assembly != STRUCTURED_ASYNC_REG
        source = _input(tmp_path, name + ".mlir", assembly)
        result = _run([optimizer, source, "--gfir-to-hwir"])
        assert result.returncode != 0
        assert diagnostic in result.stderr
