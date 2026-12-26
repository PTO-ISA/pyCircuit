// Old GFIR has no labels. Verification is read-only, whereas explicit
// classification is idempotent and leaves hardware semantics unchanged.
// RUN: %pycircuit_opt %s --gfir-verify -o %t.old
// RUN: %pycircuit_opt %t.old --gfir-classify-tables --gfir-verify -o %t.tagged
// RUN: %FileCheck %s --input-file=%t.tagged
// RUN: %pycircuit_opt %t.tagged --gfir-classify-tables -o %t.again
// RUN: diff %t.tagged %t.again
// RUN: %pycircuit_opt %t.old --gfir-to-hwir --ac-verify-hardware -o %t.old.hw
// RUN: %pycircuit_opt %t.tagged --gfir-to-hwir --ac-verify-hardware -o %t.tagged.hw
// RUN: diff %t.old.hw %t.tagged.hw
// RUN: sed 's/gfir.table_kind = "view", gfir.table_pattern = "general"/gfir.table_kind = "view", gfir.table_pattern = "shift_history"/' %t.tagged > %t.bad
// RUN: not %pycircuit_opt %t.bad --gfir-verify 2>&1 | %FileCheck %s --check-prefix=BAD
// RUN: not %pycircuit_link --verify-only --design %t.bad 2>&1 | %FileCheck %s --check-prefix=BAD
// RUN: sed 's/gfir.table_kind = "view", //' %t.tagged > %t.half
// RUN: not %pycircuit_opt %t.half --gfir-verify 2>&1 | %FileCheck %s --check-prefix=HALF
// RUN: %pycircuit_opt %S/structured-gfir-compact-history.mlir --gfir-compact-history-state --gfir-classify-tables --gfir-verify | %FileCheck %s --check-prefix=SHIFT
// RUN: %pycircuit_opt %S/structured-gfir-history-cursor.mlir --gfir-classify-tables --gfir-verify | %FileCheck %s --check-prefix=GENERAL

// CHECK: gfir.table_kind = "constant", gfir.table_pattern = "general"
// CHECK: gfir.var @entries {{.*}}gfir.table_kind = "state", gfir.table_pattern = "general"
// CHECK: gfir.table_kind = "view", gfir.table_pattern = "general"
// CHECK: gfir.table_kind = "computed", gfir.table_pattern = "general"
// CHECK: gfir.table_kind = {r0 = "computed", r1 = "computed"}, gfir.table_pattern = {r0 = "general", r1 = "general"}
// BAD: incorrect table classification, expected gfir.table_kind = "view", gfir.table_pattern = "general"
// HALF: requires gfir.table_kind and gfir.table_pattern together
// SHIFT: gfir.var {{.*}}gfir.table_kind = {history = "state"}, gfir.table_pattern = {history = "shift_history"}
// GENERAL: gfir.var {{.*}}gfir.table_kind = {rows = "state"}, gfir.table_pattern = {rows = "general"}

#loc = {path = "labels.gfir", line = 1 : i64, column = 1 : i64, end_line = 1 : i64, end_column = 2 : i64}
#origin = {site = {definition = @Labels, ast_path = []}, expansion = []}
#zero = #ac.static_expr<{kind = "literal", location = #loc, origin = #origin, value = {kind = "integer", value = #ac.math_int<0>}}>
#one = #ac.static_expr<{kind = "literal", location = #loc, origin = #origin, value = {kind = "integer", value = #ac.math_int<1>}}>
#two = #ac.static_expr<{kind = "literal", location = #loc, origin = #origin, value = {kind = "integer", value = #ac.math_int<2>}}>
!bit = !ac.bits<#one>
!rows = !ac.table<[#two], !bit>

module attributes {gfir.contract = 1 : i64, gfir.profile = "pycircuit-v1"} {
  gfir.module @Labels(%in: !bit) -> (!rows, !rows)
      attributes {source_owner = {package = "", path = "labels.py"}, input_names = ["in"], output_names = ["left", "right"], domains = ["default"]} {
    %zero = "ac.bits.constant4"() {pattern = "0"} : () -> !bit
    %init = "ac.table.splat"(%zero) {shape = [#two]} : (!bit) -> !rows
    gfir.var @entries init %init : !rows
    %old = gfir.read @entries : !rows
    %rotated = "ac.table.view"(%old) {kind = "rotate", parameters = {axis = #zero, offset = #one}} : (!rows) -> !rows
    %dynamic = "ac.table.splat"(%in) {shape = [#two]} : (!bit) -> !rows
    %results:2 = "ac.table.map"(%rotated, %dynamic) ({
    ^bb0(%i: !bit, %a: !bit, %b: !bit):
      "ac.yield"(%a, %b) : (!bit, !bit) -> ()
    }) {shape = [#two], operandSegmentSizes = array<i32: 2, 0>} : (!rows, !rows) -> (!rows, !rows)
    gfir.rule @store(%next = %dynamic : !rows) -> () {
      gfir.write @entries, %next : !rows
      gfir.yield
    }
    gfir.yield %results#0, %results#1 : !rows, !rows
  }
  gfir.root @Labels kind "module" {domains = [{name = "default", edge = "rising", clock = {generated = "pyc_clk"}, reset = {generated = "pyc_rst"}}]}
}
