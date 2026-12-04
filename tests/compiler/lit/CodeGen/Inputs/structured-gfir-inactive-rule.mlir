#loc = {path = "inactive_rule.py", line = 1 : i64, column = 1 : i64, end_line = 1 : i64, end_column = 2 : i64}
#origin = {site = {definition = @InactiveRule, ast_path = []}, expansion = []}
#w1 = #ac.static_expr<{kind = "literal", location = #loc, origin = #origin, value = {kind = "integer", value = #ac.math_int<1>}}>
#w8 = #ac.static_expr<{kind = "literal", location = #loc, origin = #origin, value = {kind = "integer", value = #ac.math_int<8>}}>
!bit = !ac.bits<#w1>
!byte = !ac.bits<#w8>

module attributes {gfir.contract = 1 : i64} {
  gfir.module @InactiveRule(%enable: !bit, %permit: !bit, %data: !byte) -> (!byte, !byte, !byte)
      attributes {source_owner = {package = "", path = "inactive_rule.py"},
                  input_names = ["enable", "permit", "data"],
                  output_names = ["saved", "background", "visible"], domains = ["default"]} {
    %zero = "ac.bits.constant4"() {pattern = "00000000"} : () -> !byte
    %mask = "ac.bits.constant4"() {pattern = "00111100"} : () -> !byte
    %bias = "ac.bits.constant4"() {pattern = "00000111"} : () -> !byte
    %scale = "ac.bits.constant4"() {pattern = "00000011"} : () -> !byte
    %shared = "ac.bits.binary"(%data, %mask) {opcode = "xor"} : (!byte, !byte) -> !byte
    %biased = "ac.bits.binary"(%shared, %bias) {opcode = "add"} : (!byte, !byte) -> !byte
    %proposal = "ac.bits.binary"(%biased, %scale) {opcode = "mul"} : (!byte, !byte) -> !byte

    gfir.var @saved init %zero : !byte
    gfir.var @background init %zero : !byte
    gfir.rule @record_input(%value = %shared : !byte) -> () {
      gfir.write @background, %value : !byte
      gfir.yield
    }
    gfir.rule @update(%enabled = %enable : !bit, %permitted = %permit : !bit,
                     %next = %proposal : !byte) -> () {
      gfir.guard %enabled : !bit loc("inactive_rule.py":12:1)
      gfir.guard %permitted : !bit loc("inactive_rule.py":13:1)
      gfir.write @saved, %next : !byte
      gfir.yield
    }
    %saved = gfir.read @saved : !byte
    %background = gfir.read @background : !byte
    gfir.yield %saved, %background, %shared : !byte, !byte, !byte
  }
  gfir.root @InactiveRule kind "module" {domains = [
    {name = "default", edge = "rising", clock = {generated = "pyc_clk"}, reset = {generated = "pyc_rst"}}
  ]}
}
