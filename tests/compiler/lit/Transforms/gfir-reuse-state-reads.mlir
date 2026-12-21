// RUN: %pycircuit_opt %s --gfir-reuse-reads --gfir-verify | %FileCheck %s

#loc = {path = "counter.py", line = 1 : i64, column = 1 : i64, end_line = 1 : i64, end_column = 2 : i64}
#origin = {site = {definition = @Counter, ast_path = []}, expansion = []}
#w8 = #ac.static_expr<{kind = "literal", location = #loc, origin = #origin, value = {kind = "integer", value = #ac.math_int<8>}}>
!b8 = !ac.bits<#w8>

module attributes {gfir.contract = 1 : i64} {
  gfir.module @Counter() -> (!b8, !b8, !b8, !b8)
      attributes {source_owner = {package = "", path = "counter.py"},
                  input_names = [], output_names = ["before", "after", "again", "cleared"], domains = ["default"]} {
    %zero = "ac.bits.constant4"() {pattern = "00000000"} : () -> !b8
    gfir.var @count init %zero : !b8
    gfir.var @other init %zero : !b8

    // The write to @other consumes the original read, while the write to
    // @count and the Method call each establish a different version.
    // CHECK-LABEL: gfir.rule @update
    // CHECK: %[[OLD:[0-9]+]] = gfir.read @count
    // CHECK-NEXT: gfir.write @other, %[[OLD]]
    // CHECK-NEXT: %[[ONE:[0-9]+]] = "ac.bits.constant4"
    // CHECK-NEXT: gfir.write @count, %[[ONE]]
    // CHECK-NEXT: %[[NEW:[0-9]+]] = gfir.read @count
    // CHECK-NEXT: gfir.call self["clear"]()
    // CHECK-NEXT: %[[CLEARED:[0-9]+]] = gfir.read @count
    // CHECK-NEXT: gfir.yield %[[OLD]], %[[NEW]], %[[NEW]], %[[CLEARED]]
    gfir.rule @update() -> (!b8, !b8, !b8, !b8) {
      %before = gfir.read @count : !b8
      gfir.write @other, %before : !b8
      %same = gfir.read @count : !b8
      %one = "ac.bits.constant4"() {pattern = "00000001"} : () -> !b8
      gfir.write @count, %one : !b8
      %after = gfir.read @count : !b8
      %again = gfir.read @count : !b8
      gfir.call self["clear"]() : () -> ()
      %cleared = gfir.read @count : !b8
      gfir.yield %same, %after, %again, %cleared : !b8, !b8, !b8, !b8
    }

    gfir.method @clear() -> () {
      %zero = "ac.bits.constant4"() {pattern = "00000000"} : () -> !b8
      gfir.write @count, %zero : !b8
      gfir.yield
    }

    %before = gfir.result @update[0] : !b8
    %after = gfir.result @update[1] : !b8
    %again = gfir.result @update[2] : !b8
    %cleared = gfir.result @update[3] : !b8
    gfir.yield %before, %after, %again, %cleared : !b8, !b8, !b8, !b8
  }
  gfir.root @Counter kind "module" {domains = [{name = "default", edge = "rising", clock = {generated = "pyc_clk"}, reset = {generated = "pyc_rst"}}]}
}
