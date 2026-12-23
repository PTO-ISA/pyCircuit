// The root also publishes the input transform used in its whole-state proposal.
// RUN: %pycircuit_opt %s --gfir-verify -o %t.gfir
// RUN: %pycircuit_emit %t.gfir --input-stage gfir --target cpp > %t.behavior.json
// RUN: %pycircuit_opt %t.gfir --gfir-to-hwir --ac-verify-hardware -o %t.hwir
// RUN: %pycircuit_emit %t.hwir --target cpp > %t.final.json
// RUN: for mode in behavior final; do %python %inputs/unpack_bundle.py %t.$mode.json %t.$mode && %cxx -std=c++20 -pthread -I%include -I%t.$mode %inputs/structured-gfir-history-cursor.cpp @%t.$mode/sources.rsp -o %t.$mode.exe && %t.$mode.exe || exit; done

#loc = {path = "history.gfir", line = 1 : i64, column = 1 : i64, end_line = 1 : i64, end_column = 2 : i64}
#origin = {site = {definition = @History, ast_path = []}, expansion = []}
#zero = #ac.static_expr<{kind = "literal", location = #loc, origin = #origin, value = {kind = "integer", value = #ac.math_int<0>}}>
#w1 = #ac.static_expr<{kind = "literal", location = #loc, origin = #origin, value = {kind = "integer", value = #ac.math_int<1>}}>
#w3 = #ac.static_expr<{kind = "literal", location = #loc, origin = #origin, value = {kind = "integer", value = #ac.math_int<3>}}>
#w5 = #ac.static_expr<{kind = "literal", location = #loc, origin = #origin, value = {kind = "integer", value = #ac.math_int<5>}}>
#w8 = #ac.static_expr<{kind = "literal", location = #loc, origin = #origin, value = {kind = "integer", value = #ac.math_int<8>}}>
!b1 = !ac.bits<#w1>
!b3 = !ac.bits<#w3>
!b8 = !ac.bits<#w8>
!Rows = !ac.table<[#w5], !b8>
!State = !ac.struct<"HistoryState">

module attributes {gfir.contract = 1 : i64} {
  ac.struct "HistoryState" fields [{name = "rows", type = !Rows}, {name = "last", type = !b8}]
  gfir.module @History(%enable: !b1, %index: !b3, %data: !b8) -> (!Rows, !b8, !b8)
      attributes {source_owner = {package = "", path = "history.py"}, domains = ["default"], input_names = ["enable", "index", "data"], output_names = ["rows", "last", "received"]} {
    %initial = "ac.bits.constant4"() {pattern = "00000111"} : () -> !b8
    %init = "ac.table.splat"(%initial) {shape = [#w5]} : (!b8) -> !Rows
    %state0 = ac.struct.create(%init, %initial) : (!Rows, !b8) -> !State
    gfir.var @state init %state0 : !State
    %state = gfir.read @state : !State
    %old = ac.struct.get %state["rows"] : (!State) -> !Rows
    %last = ac.struct.get %state["last"] : (!State) -> !b8
    %shifted = "ac.table.view"(%old) {kind = "rotate", parameters = {axis = #zero, offset = #w1}} : (!Rows) -> !Rows
    %patched = "ac.table.map"(%shifted, %index, %data) ({
    ^bb0(%row: !b3, %previous: !b8, %key: !b3, %new: !b8):
      %hit = "ac.bits.compare"(%row, %key) {predicate = "eq"} : (!b3, !b3) -> !b1
      %chosen = "ac.bits.select"(%hit, %new, %previous) : (!b1, !b8, !b8) -> !b8
      "ac.yield"(%chosen) : (!b8) -> ()
    }) {shape = [#w5], operandSegmentSizes = array<i32: 1, 2>} : (!Rows, !b3, !b8) -> !Rows
    %received = "ac.bits.unary"(%data) {opcode = "not"} : (!b8) -> !b8
    %next = ac.struct.create(%patched, %received) : (!Rows, !b8) -> !State
    gfir.rule @advance(%proposed = %next : !State, %active = %enable : !b1) -> () {
      %committed = gfir.read @state : !State
      %choice = gfir.if %active : !b1 -> (!State) {
        gfir.yield %proposed : !State
      } else {
        gfir.yield %committed : !State
      }
      gfir.write @state, %choice : !State
      gfir.yield
    }
    gfir.yield %old, %last, %received : !Rows, !b8, !b8
  }
  gfir.root @History kind "module" {domains = [{name = "default", edge = "rising", clock = {generated = "pyc_clk"}, reset = {generated = "pyc_rst"}}]}
}
