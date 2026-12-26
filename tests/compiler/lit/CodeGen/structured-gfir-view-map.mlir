// Rotate and slice a rank-one input, map with an explicit capture, export
// another view as a whole table, and independently read a view in a Rule.
// RUN: %pycircuit_opt %s --gfir-classify-tables --gfir-verify -o %t.gfir
// RUN: %pycircuit_emit %t.gfir --input-stage gfir --target cpp > %t.json
// RUN: %python %inputs/unpack_bundle.py %t.json %t.dir
// RUN: %cxx -std=c++20 -pthread -I%include -I%t.dir %inputs/structured-gfir-view-map.cpp @%t.dir/sources.rsp -o %t.exe
// RUN: %t.exe

#loc = {path = "rows.py", line = 1 : i64, column = 1 : i64, end_line = 1 : i64, end_column = 2 : i64}
#origin = {site = {definition = @table_demo.rows.Rows, ast_path = []}, expansion = []}
#neg = #ac.static_expr<{kind = "literal", location = #loc, origin = #origin, value = {kind = "integer", value = #ac.math_int<-1>}}>
#zero = #ac.static_expr<{kind = "literal", location = #loc, origin = #origin, value = {kind = "integer", value = #ac.math_int<0>}}>
#one = #ac.static_expr<{kind = "literal", location = #loc, origin = #origin, value = {kind = "integer", value = #ac.math_int<1>}}>
#two = #ac.static_expr<{kind = "literal", location = #loc, origin = #origin, value = {kind = "integer", value = #ac.math_int<2>}}>
#three = #ac.static_expr<{kind = "literal", location = #loc, origin = #origin, value = {kind = "integer", value = #ac.math_int<3>}}>
#five = #ac.static_expr<{kind = "literal", location = #loc, origin = #origin, value = {kind = "integer", value = #ac.math_int<5>}}>
!u1 = !ac.bits<1>
!u2 = !ac.bits<2>
!u3 = !ac.bits<3>
!u8 = !ac.bits<8>
!u80 = !ac.bits<80>
!rows = !ac.table<[#five], !u8>
!part = !ac.table<[#three], !u8>

module attributes {ac.source_units = [{package = "table_demo", path = "rows.py"}], gfir.contract = 1 : i64, gfir.hierarchy = 1 : i64, gfir.profile = "pycircuit-v1"} {
  gfir.module @table_demo.rows.Rows(%rows: !rows, %bias: !u8, %coord: !u80) -> (!part, !part, !rows, !u2, !u1, !u8, !u8)
      attributes {source_owner = {package = "table_demo", path = "rows.py"}, input_names = ["rows", "bias", "coord"], output_names = ["sums", "replaced", "rotated", "index", "valid", "selected", "previous"], domains = ["default"]} {
    %initial = "ac.bits.constant"() {value = #ac.math_int<0>} : () -> !u8
    gfir.var @saved init %initial : !u8
    %old = gfir.read @saved : !u8
    %right = "ac.table.view"(%rows) {kind = "rotate", parameters = {axis = #zero, offset = #neg}} : (!rows) -> !rows
    %part = "ac.table.view"(%right) {kind = "slice", parameters = {offsets = [#zero], sizes = [#three], strides = [#two]}} : (!rows) -> !part
    %left = "ac.table.view"(%rows) {kind = "rotate", parameters = {axis = #zero, offset = #one}} : (!rows) -> !rows
    %mapped:2 = "ac.table.map"(%part, %bias) ({
    ^bb0(%i: !u2, %a: !u8, %offset: !u8):
      %widen = "ac.bits.resize"(%i) {mode = "zext"} : (!u2) -> !u8
      %value = "ac.bits.binary"(%a, %offset) {opcode = "add"} : (!u8, !u8) -> !u8
      %sum = "ac.bits.binary"(%value, %widen) {opcode = "add"} : (!u8, !u8) -> !u8
      %z = "ac.bits.constant4"() {pattern = "00"} : () -> !u2
      %first = "ac.bits.compare"(%i, %z) {predicate = "eq"} : (!u2, !u2) -> !u1
      %next = "ac.bits.select"(%first, %offset, %a) : (!u1, !u8, !u8) -> !u8
      "ac.yield"(%sum, %next) : (!u8, !u8) -> ()
    }) {shape = [#three], operandSegmentSizes = array<i32: 1, 1>} : (!part, !u8) -> (!part, !part)
    %index = "ac.table.index"(%coord) {shape = [#three]} : (!u80) -> !u2
    %value, %valid = "ac.table.get"(%part, %index) : (!part, !u2) -> (!u8, !u1)
    %selected = "ac.bits.select"(%valid, %value, %bias) : (!u1, !u8, !u8) -> !u8
    gfir.rule @advance(%table = %rows : !rows) -> () {
      %history = "ac.table.view"(%table) {kind = "rotate", parameters = {axis = #zero, offset = #neg}} : (!rows) -> !rows
      %first = "ac.bits.constant"() {value = #ac.math_int<0>} : () -> !u1
      %value = "ac.table.read"(%history, %first) : (!rows, !u1) -> !u8
      gfir.write @saved, %value : !u8
      gfir.yield
    }
    gfir.yield %mapped#0, %mapped#1, %left, %index, %valid, %selected, %old : !part, !part, !rows, !u2, !u1, !u8, !u8
  }
  gfir.root @table_demo.rows.Rows kind "module" {domains = [{name = "default", edge = "rising", clock = {generated = "pyc_clk"}, reset = {generated = "pyc_rst"}}]}
}
