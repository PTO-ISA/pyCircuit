#indexMask = #ac.static_expr<{kind = "literal", value = {kind = "integer", value = #ac.math_int<1>}, origin = {site = {definition = @Fields, ast_path = []}, expansion = []}, location = {path = "fields.py", line = 1 : i64, column = 1 : i64, end_line = 1 : i64, end_column = 2 : i64}}>
#w1 = #ac.static_expr<{kind = "literal", value = {kind = "integer", value = #ac.math_int<1>}, origin = {site = {definition = @Fields, ast_path = []}, expansion = []}, location = {path = "fields.py", line = 1 : i64, column = 1 : i64, end_line = 1 : i64, end_column = 2 : i64}}>
#w2 = #ac.static_expr<{kind = "literal", value = {kind = "integer", value = #ac.math_int<2>}, origin = {site = {definition = @Fields, ast_path = []}, expansion = []}, location = {path = "fields.py", line = 1 : i64, column = 1 : i64, end_line = 1 : i64, end_column = 2 : i64}}>
#w3 = #ac.static_expr<{kind = "literal", value = {kind = "integer", value = #ac.math_int<3>}, origin = {site = {definition = @Fields, ast_path = []}, expansion = []}, location = {path = "fields.py", line = 1 : i64, column = 1 : i64, end_line = 1 : i64, end_column = 2 : i64}}>
#w23 = #ac.static_expr<{kind = "literal", value = {kind = "integer", value = #ac.math_int<23>}, origin = {site = {definition = @Fields, ast_path = []}, expansion = []}, location = {path = "fields.py", line = 1 : i64, column = 1 : i64, end_line = 1 : i64, end_column = 2 : i64}}>
!b1 = !ac.bits<#w1>
!b2 = !ac.bits<#w2>
!b23 = !ac.bits<#w23>
!Rows = !ac.table<[#w3], !b23>
!Inner = !ac.struct<"Inner">
!Outer = !ac.struct<"Outer">
!FieldsResult = !ac.struct<"FieldsResult">
module attributes {gfir.contract = 1 : i64, gfir.profile = "pycircuit-v1"} {
  ac.struct "Inner" fields [{name = "tag", type = !b23}, {name = "rows", type = !Rows}]
  ac.struct "Outer" fields [{name = "untouched", type = !b23}, {name = "nested", type = !Inner}]
  ac.struct "FieldsResult" fields [{name = "old", type = !Outer}, {name = "snapshot", type = !Outer}, {name = "candidate", type = !Outer}, {name = "local", type = !Outer}, {name = "rows", type = !Rows}, {name = "selected", type = !b23}, {name = "in_range", type = !b1}]
  gfir.module @Fields(%raw: !b2, %data: !b23, %tag: !b23) -> (!FieldsResult)
      attributes {source_owner = {package = "", path = "fields.py"}, input_names = ["raw", "data", "tag"], output_names = ["result"], domains = ["default"]} {
    %keep = "ac.bits.constant4"() {pattern = "10100101000000010100101"} : () -> !b23
    %tag0 = "ac.bits.constant4"() {pattern = "00111100000000000111100"} : () -> !b23
    %row0 = "ac.bits.constant4"() {pattern = "00010001000000000010001"} : () -> !b23
    %rows = "ac.table.splat"(%row0) {shape = [#w3]} : (!b23) -> !Rows
    %inner = ac.struct.create(%tag0, %rows) : (!b23, !Rows) -> !Inner
    %initial = ac.struct.create(%keep, %inner) : (!b23, !Inner) -> !Outer
    %s = gfir.var @s init %initial : !Outer
    gfir.rule @update(%r = %raw : !b2, %d = %data : !b23, %t = %tag : !b23,
                  %s = %s : !ac.state<!Outer>, %keep = %keep : !b23, %row0 = %row0 : !b23) -> (!FieldsResult) {
      %one1 = "ac.bits.constant4"() {pattern = "1"} : () -> !b1
      %mask = "ac.bits.constant"() {value = #indexMask} : () -> !b2
      %index = "ac.bits.binary"(%r, %mask) {opcode = "and"} : (!b2, !b2) -> !b2
      gfir.write %s["nested"]["tag"], %t : (!ac.state<!Outer>, !b23) -> ()
      %before = gfir.read %s : (!ac.state<!Outer>) -> !Outer
      gfir.write %s["nested"]["rows"][%index : !b2], %d : (!ac.state<!Outer>, !b23) -> ()
      gfir.write %s["nested"]["tag"], %d : (!ac.state<!Outer>, !b23) -> ()
      %after = gfir.read %s : (!ac.state<!Outer>) -> !Outer
      %before_nested = ac.struct.get %before["nested"] : (!Outer) -> !Inner
      %base = ac.struct.create(%keep, %before_nested) : (!b23, !Inner) -> !Outer
      %local = gfir.struct.set %base["nested", "tag"], %t : (!Outer, !b23) -> !Outer
      %local_rows = "ac.table.splat"(%row0) {shape = [#w3]} : (!b23) -> !Rows
      %local_table = gfir.table.set %local_rows[%index], %d : (!Rows, !b2, !b23) -> !Rows
      %result = ac.struct.create(%before, %after, %after, %local, %local_table, %row0, %one1) : (!Outer, !Outer, !Outer, !Outer, !Rows, !b23, !b1) -> !FieldsResult
      gfir.yield %result : !FieldsResult
    }
    %old = gfir.read %s : (!ac.state<!Outer>) -> !Outer
    %prior = ac.struct.get %old["nested"] : (!Outer) -> !Inner
    %prior_rows = ac.struct.get %prior["rows"] : (!Inner) -> !Rows
    %selected, %in_range = "ac.table.get"(%prior_rows, %raw) : (!Rows, !b2) -> (!b23, !b1)
    %result = gfir.result @update[0] : !FieldsResult
    gfir.yield %result : !FieldsResult
  }
  gfir.root @Fields kind "module" {domains = [{name = "default", edge = "rising", clock = {generated = "pyc_clk"}, reset = {generated = "pyc_rst"}}]}
}
