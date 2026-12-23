// All delay lanes share one sampled choice. Hold, unknown selection and reset
// are checked against the scalar history by one independent driver.
// RUN: %pycircuit_opt %s --gfir-verify -o %t.raw.gfir
// RUN: %pycircuit_opt %t.raw.gfir --gfir-compact-history-state --gfir-verify -o %t.compact.gfir
// RUN: %FileCheck %s --check-prefix=COMPACT --input-file=%t.compact.gfir
// RUN: %pycircuit_emit %t.raw.gfir --input-stage gfir --target cpp > %t.behavior.json
// RUN: for mode in raw compact; do %pycircuit_opt %t.$mode.gfir --gfir-to-hwir --ac-verify-hardware -o %t.$mode.hwir || exit; %pycircuit_emit %t.$mode.hwir --target cpp > %t.$mode.json || exit; done
// RUN: for mode in behavior raw compact; do %python %inputs/unpack_bundle.py %t.$mode.json %t.$mode && %cxx -std=c++20 -pthread -I%include -I%t.$mode %inputs/structured-gfir-compact-history.cpp @%t.$mode/sources.rsp -o %t.$mode.exe && %t.$mode.exe || exit; done

// The middle lane is only used by the shift. The packed rotation needs no
// scalar lookup of that lane.
// COMPACT-COUNT-2: ac.table.get
// COMPACT-NOT: ac.table.get
// COMPACT: ac.table.view
// COMPACT-SAME: "rotate"
// COMPACT-NOT: ac.table.get

#loc = {path = "compact.gfir", line = 1 : i64, column = 1 : i64, end_line = 1 : i64, end_column = 2 : i64}
#origin = {site = {definition = @History, ast_path = []}, expansion = []}
#w1 = #ac.static_expr<{kind = "literal", location = #loc, origin = #origin, value = {kind = "integer", value = #ac.math_int<1>}}>
#w8 = #ac.static_expr<{kind = "literal", location = #loc, origin = #origin, value = {kind = "integer", value = #ac.math_int<8>}}>
!b1 = !ac.bits<#w1>
!b8 = !ac.bits<#w8>

module attributes {gfir.contract = 1 : i64} {
  ac.struct "pyc_gfir_history_state.Marker" fields [{name = "tag", type = !b8}]
  gfir.module @History(%enable: !b1, %data: !b8) -> (!b8, !b8, !b8)
      attributes {source_owner = {package = "", path = "compact.py"}, input_names = ["enable", "data"], output_names = ["first", "third", "digest"], domains = ["default"]} {
    %initial = "ac.bits.constant4"() {pattern = "00010010"} : () -> !b8
    gfir.var @head init %initial : !b8
    gfir.var @middle init %initial : !b8
    gfir.var @tail init %initial : !b8
    gfir.var @mix init %initial : !b8
    gfir.rule @advance(%active = %enable : !b1, %sample = %data : !b8) -> () {
      %a = gfir.read @head : !b8
      %b = gfir.read @middle : !b8
      %c = gfir.read @tail : !b8
      %old_mix = gfir.read @mix : !b8
      %value = "ac.bits.binary"(%a, %c) {opcode = "xor"} : (!b8, !b8) -> !b8
      %next_a = "ac.bits.select"(%active, %sample, %a) : (!b1, !b8, !b8) -> !b8
      %next_b = "ac.bits.select"(%active, %a, %b) : (!b1, !b8, !b8) -> !b8
      %next_c = "ac.bits.select"(%active, %b, %c) : (!b1, !b8, !b8) -> !b8
      %next_mix = "ac.bits.select"(%active, %value, %old_mix) : (!b1, !b8, !b8) -> !b8
      gfir.write @head, %next_a : !b8
      gfir.write @middle, %next_b : !b8
      gfir.write @tail, %next_c : !b8
      gfir.write @mix, %next_mix : !b8
      gfir.yield
    }
    %first = gfir.read @head : !b8
    %third = gfir.read @tail : !b8
    %digest = gfir.read @mix : !b8
    gfir.yield %first, %third, %digest : !b8, !b8, !b8
  }
  gfir.root @History kind "module" {domains = [{name = "default", edge = "rising", clock = {generated = "pyc_clk"}, reset = {generated = "pyc_rst"}}]}
}
