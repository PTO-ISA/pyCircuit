"""Verify the native final and Structured GFIR storage boundaries."""

import re
from pathlib import Path

import pytest
from test_anchor_state_reset import (
    PORT_DOMAIN_WRAPPER,
    SAMPLED_COUNTER_MODULES,
    STRUCTURED_ASYNC_FIFO,
    STRUCTURED_ASYNC_REG,
    STRUCTURED_BARRIER_LANE,
    STRUCTURED_PORT_DOMAIN_CDC,
    STRUCTURED_SHARED_RESET_FIFO,
    STRUCTURED_TWO_DOMAIN_BARRIER,
    _registered_clock_assembly,
)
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

FIFO_CLOCK_ALIAS_WRAPPER = """
  "ac.module"() ({
  ^bb0(%data: !ac.bits<9>, %push: !ac.bits<1>, %pop: !ac.bits<1>, %clk: !ac.bits<1>, %rst: !ac.bits<1>):
    %ports:4 = "ac.instance"(%data, %push, %pop, %clk, %clk, %rst) {
      callee = @cdc.shared.Buffer, instance_name = "fifo", parameters = [], type_arguments = [],
      occurrence = {site = {definition = @cdc.shared.Alias, ast_path = []}, expansion = []},
      ac.domain_bindings = {W = "W", R = "W"}
    } : (!ac.bits<9>, !ac.bits<1>, !ac.bits<1>, !ac.bits<1>, !ac.bits<1>, !ac.bits<1>) -> (!ac.bits<9>, !ac.bits<9>, !ac.bits<1>, !ac.bits<1>)
    "ac.yield"(%ports#0, %ports#1, %ports#2, %ports#3) : (!ac.bits<9>, !ac.bits<9>, !ac.bits<1>, !ac.bits<1>) -> ()
  }) {sym_name = "cdc.shared.Alias", source_owner = {package = "cdc", path = "shared.py"},
       parameters = [], type_parameters = [], input_names = ["data", "push", "pop", "pyc_clk", "pyc_rst"],
       output_names = ["head", "checksum", "write_ready", "read_ready"],
       function_type = (!ac.bits<9>, !ac.bits<1>, !ac.bits<1>, !ac.bits<1>, !ac.bits<1>) -> (!ac.bits<9>, !ac.bits<9>, !ac.bits<1>, !ac.bits<1>),
       ac.domain_inputs = {clock = 3 : i64, reset = 4 : i64}, ac.domain_clock_inputs = {W = 3 : i32},
       ac.domain_params = ["W"], ac.default_domain = "W"} : () -> ()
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
        "state initializer requires a closed static literal/constructor DAG"
        in failed.stderr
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
        tmp_path,
        "dynamic-index.mlir",
        assembly.replace("%levels, %low)", "%levels, %en)"),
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
    wrong_domain = STRUCTURED_ASYNC_REG.replace(
        'source_domain = "W"', 'source_domain = "X"'
    )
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


@pytest.mark.parametrize("reset", ["%wrst", "%rrst"], ids=["write", "read"])
def test_fifo_availability_cannot_feed_either_reset(tmp_path: Path, reset: str) -> None:
    optimizer = _native("pycircuit-opt")
    reference = _input(tmp_path, "independent-resets.mlir", STRUCTURED_ASYNC_FIFO)
    _ok(_run([optimizer, reference, "--gfir-to-hwir"]))
    feedback = STRUCTURED_ASYNC_FIFO.replace(f", {reset},", ", %write_ready,", 1)
    assert feedback != STRUCTURED_ASYNC_FIFO
    changed = _input(tmp_path, "feedback.mlir", feedback)
    result = _run([optimizer, changed, "--gfir-to-hwir"])
    assert result.returncode == 1
    assert "pins must match their declared domain inputs" in result.stderr


def test_reset_control_cannot_serve_as_payload_in_another_domain(
    tmp_path: Path,
) -> None:
    optimizer = _native("pycircuit-opt")
    original = _input(tmp_path, "port-domains.mlir", STRUCTURED_PORT_DOMAIN_CDC)
    _ok(_run([optimizer, original, "--gfir-to-hwir"]))
    # The shared reset is legal at both CDC reset ports. Its ordinary source
    # domain is still W, so it cannot replace the R payload of to_w.
    changed = STRUCTURED_PORT_DOMAIN_CDC.replace(
        "(%rclk, %wclk, %rst, %bdata)", "(%rclk, %wclk, %rst, %rst)", 1
    )
    assert changed != STRUCTURED_PORT_DOMAIN_CDC
    data = _input(tmp_path, "reset-as-r-payload.mlir", changed)
    failed = _run([optimizer, data, "--gfir-to-hwir"])
    assert failed.returncode == 1
    assert (
        "ordinary data/control connection crosses actual clock domains" in failed.stderr
    )


@pytest.mark.parametrize(
    ("output", "source_input"),
    [(2, "%arg4"), (3, "%rst")],
    ids=["foreign-data-companion", "reset-companion"],
)
def test_final_output_companions_keep_their_domains(
    tmp_path: Path, output: int, source_input: str
) -> None:
    optimizer = _native("pycircuit-opt")
    source = _input(tmp_path, "port-domains.mlir", STRUCTURED_PORT_DOMAIN_CDC)
    final = _ok(_run([optimizer, source, "--gfir-to-hwir"]))
    layout = (
        "ac.internal_ports = {source_inputs = 5 : i64, source_outputs = 2 : i64, "
        "root_inputs = []}, ac.output_validity = [2 : i64, 3 : i64]"
    )
    marker = "}) {ac.default_domain"
    assert final.count(marker) == 1
    final = final.replace(marker, f"}}) {{{layout}, ac.default_domain")
    if output == 3:
        # Forward reset through a real wrapper. The child's read companion
        # still belongs to R even though the same value resets both domains.
        final = final.replace(
            ', ac.port_domains = {inputs = {adata = "W", bdata = "R"}, '
            'outputs = {aq2_data = "W", bq2_data = "R"}}',
            "",
        ).replace(', ac.default_domain = "W"', "")
        position = final.index('  "ac.system"')
        final = (
            final[:position]
            + PORT_DOMAIN_WRAPPER.replace("@AVAILABILITY@", layout)
            + final[position:].replace("@cdc.ports.Top", "@cdc.ports.Entry")
        )

    original = _input(tmp_path, "known-output-domains.mlir", final)
    _ok(_run([optimizer, original, "--ac-verify-hardware"]))
    matches = list(re.finditer(r'"ac.yield"\(([^)]+)\)', final))
    target = matches[-1]
    operands = target[1].split(", ")
    assert len(operands) == 4
    assert operands[output] != source_input
    operands[output] = source_input
    mutated = final[: target.start(1)] + ", ".join(operands) + final[target.end(1) :]
    changed = _input(tmp_path, "wrong-companion.mlir", mutated)
    failed = _run([optimizer, changed, "--ac-verify-hardware"])
    assert failed.returncode == 1
    assert (
        "ordinary data/control connection crosses actual clock domains" in failed.stderr
    )


def test_registered_derived_clock_profile_rejects_logical_table_storage(
    tmp_path: Path,
) -> None:
    optimizer = _native("pycircuit-opt")
    scalar = _registered_clock_assembly(False, hierarchical=True)
    original = _input(tmp_path, "scalar-counter.mlir", scalar)
    _ok(_run([optimizer, original, "--gfir-to-hwir"]))
    table = (
        SAMPLED_COUNTER_MODULES.replace(
            "    gfir.var @value",
            '    %blank = "ac.table.splat"(%zero) {shape = [#extent]} : (!state) -> !lanes\n'
            "    gfir.var @lanes init %blank : !lanes\n"
            "    gfir.var @value",
            1,
        )
        .replace(
            '      "gfir.write"(%next) {state = @value} : (!state) -> ()',
            '      "gfir.write"(%next) {state = @value} : (!state) -> ()\n'
            '      %packed = "ac.table.splat"(%next) {shape = [#extent]} : (!state) -> !lanes\n'
            '      "gfir.write"(%packed) {state = @lanes} : (!lanes) -> ()',
            1,
        )
        .replace(
            "    %q = gfir.read @value : !state",
            "    %current = gfir.read @lanes : !lanes\n"
            '    %index = "ac.bits.constant"() {value = #ac.math_int<0>} : () -> !bit\n'
            '    %q = "ac.table.read"(%current, %index) : (!lanes, !bit) -> !state',
            1,
        )
    )
    aliases = (
        '#extent = #ac.static_expr<{kind = "literal", value = '
        '{kind = "integer", value = #ac.math_int<2>}}>\n'
        "!lanes = !ac.table<[#extent], !state>\n"
    )
    mutant = scalar.replace("module attributes", aliases + "module attributes", 1)
    mutant = mutant.replace(SAMPLED_COUNTER_MODULES, table, 1)
    assert "gfir.var @lanes" in mutant
    changed = _input(tmp_path, "table-counter.mlir", mutant)
    failed = _run([optimizer, changed, "--gfir-to-hwir"])
    assert failed.returncode == 1
    assert (
        "registered-derived profile requires scalar instance hierarchy" in failed.stderr
    )


def test_child_domain_binding_requires_its_actual_clock(tmp_path: Path) -> None:
    optimizer = _native("pycircuit-opt")
    lanes = "".join(
        STRUCTURED_BARRIER_LANE.replace("@LANE@", name).replace("@POISON@", "1")
        for name in ("Fast", "Slow")
    )
    source = _input(
        tmp_path,
        "two-domains.mlir",
        STRUCTURED_TWO_DOMAIN_BARRIER.replace("@LANES@", lanes),
    )
    hardware = _ok(_run([optimizer, source, "--gfir-to-hwir"]))
    original = _input(tmp_path, "two-actual-clocks.mlir", hardware)
    _ok(_run([optimizer, original, "--ac-verify-hardware"]))
    slow = next(
        line
        for line in hardware.splitlines()
        if 'instance_name = "slow"' in line
        and 'ac.domain_bindings = {default = "R"}' in line
    )
    # Keep the parent's R declaration and pass the W sibling's actual clock.
    wrong_pin = slow.replace("(%arg1, %arg2)", "(%arg0, %arg2)", 1)
    assert wrong_pin != slow
    altered = _input(tmp_path, "other-clock.mlir", hardware.replace(slow, wrong_pin, 1))
    failed = _run([optimizer, altered, "--ac-verify-hardware"])
    assert failed.returncode == 1
    assert (
        "ordinary data/control connection crosses actual clock domains" in failed.stderr
    )


def test_fifo_sampling_accepts_two_formals_of_one_actual_clock(tmp_path: Path) -> None:
    optimizer = _native("pycircuit-opt")
    source = _input(tmp_path, "shared-reset.mlir", STRUCTURED_SHARED_RESET_FIFO)
    final = _ok(_run([optimizer, source, "--gfir-to-hwir"]))
    port_domains = (
        ', ac.port_domains = {inputs = {pop = "R"}, '
        'outputs = {checksum = "R", head = "R", read_ready = "R"}}'
    )
    assert port_domains in final
    # Both child domains map to W at the new boundary. The child's read and
    # write clock formals remain separate ports but share their actual SSA.
    final = final.replace(port_domains, "", 1)
    system = final.index('  "ac.system"')
    aliased = (
        final[:system]
        + FIFO_CLOCK_ALIAS_WRAPPER
        + final[system:].replace("@cdc.shared.Buffer", "@cdc.shared.Alias", 1)
    )
    good = _input(tmp_path, "actual-clock-alias.mlir", aliased)
    _ok(_run([optimizer, good, "--ac-verify-hardware"]))
    wrong = aliased.replace("%clk, %clk, %rst)", "%clk, %rst, %rst)", 1)
    assert wrong != aliased
    source = _input(tmp_path, "reset-is-not-clock.mlir", wrong)
    failed = _run([optimizer, source, "--ac-verify-hardware"])
    assert failed.returncode == 1
    assert "clock must forward an actual root clock argument" in failed.stderr


def test_cdc_refinement_preserves_source_domain_for_neutral_payload(
    tmp_path: Path,
) -> None:
    optimizer = _native("pycircuit-opt")
    neutral = STRUCTURED_ASYNC_REG.replace(
        "    %q =",
        '    %constant = "ac.bits.constant4"() {pattern = "1"} : () -> !b\n' "    %q =",
        1,
    ).replace("(%wclk, %rclk, %rst, %data)", "(%wclk, %rclk, %rst, %constant)", 1)
    source = _input(tmp_path, "neutral-payload.mlir", neutral)
    hardware = _ok(_run([optimizer, source, "--gfir-to-hwir"]))
    witness = next(
        line for line in hardware.splitlines() if '"ac.cdc.refinement"' in line
    )
    # The constant has no domain, so the compiler cannot infer the source
    # clock from its data dependency. It must preserve the authored operand.
    assert '"ac.cdc.refinement"(%arg1, %arg2, %arg3,' in witness
    assert 'source_domain = "W"' in witness
    assert 'target_domain = "R"' in witness
