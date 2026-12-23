#loc = {path = "rows.gfir", line = 1 : i64, column = 1 : i64, end_line = 1 : i64, end_column = 2 : i64}
#origin = {site = {definition = @RowAccum, ast_path = []}, expansion = []}
#w1 = #ac.static_expr<{kind = "literal", location = #loc, origin = #origin, value = {kind = "integer", value = #ac.math_int<1>}}>
#w3 = #ac.static_expr<{kind = "literal", location = #loc, origin = #origin, value = {kind = "integer", value = #ac.math_int<3>}}>
#w5 = #ac.static_expr<{kind = "literal", location = #loc, origin = #origin, value = {kind = "integer", value = #ac.math_int<5>}}>
#w8 = #ac.static_expr<{kind = "literal", location = #loc, origin = #origin, value = {kind = "integer", value = #ac.math_int<8>}}>
!b1 = !ac.bits<#w1>
!b3 = !ac.bits<#w3>
!b8 = !ac.bits<#w8>
!Rows = !ac.table<[#w5], !b8>
!Accum = !ac.struct<"Accum">
module attributes {gfir.contract = 1 : i64} {
  ac.struct "Accum" fields [{name = "rows", type = !Rows}, {name = "last", type = !b8}]
  gfir.module @RowAccum(%delta: !b8, %index: !b3) -> (!b8, !b8)
      attributes {source_owner = {package = "", path = "rows.py"}, input_names = ["delta", "index"], output_names = ["q", "last"], domains = ["default"]} {
    %initial = "ac.bits.constant4"() {pattern = "00000111"} : () -> !b8
    %init = "ac.table.splat"(%initial) {shape = [#w5]} : (!b8) -> !Rows
    %state0 = ac.struct.create(%init, %initial) : (!Rows, !b8) -> !Accum
    gfir.var @cells init %state0 : !Accum
    %state = gfir.read @cells : !Accum
    %old = ac.struct.get %state["rows"] : (!Accum) -> !Rows
    %last = ac.struct.get %state["last"] : (!Accum) -> !b8
    %next = "ac.table.map"(%old, %delta) ({
    ^bb0(%ordinal: !b3, %old_row: !b8, %k: !b8):
      %i = "ac.bits.resize"(%ordinal) {mode = "zext"} : (!b3) -> !b8
      %sum = "ac.bits.binary"(%old_row, %k) {opcode = "add"} : (!b8, !b8) -> !b8
      %row = "ac.bits.binary"(%sum, %i) {opcode = "xor"} : (!b8, !b8) -> !b8
      "ac.yield"(%row) : (!b8) -> ()
    }) {shape = [#w5], operandSegmentSizes = array<i32: 1, 1>} : (!Rows, !b8) -> !Rows
    %updated = ac.struct.create(%next, %delta) : (!Rows, !b8) -> !Accum
    gfir.rule @update(%proposal = %updated : !Accum) -> () {
      gfir.write @cells, %proposal : !Accum
      gfir.yield
    }
    %q, %in_range = "ac.table.get"(%old, %index) : (!Rows, !b3) -> (!b8, !b1)
    gfir.yield %q, %last : !b8, !b8
  }
  gfir.root @RowAccum kind "module" {domains = [{name = "default", edge = "rising", clock = {generated = "pyc_clk"}, reset = {generated = "pyc_rst"}}]}
}
