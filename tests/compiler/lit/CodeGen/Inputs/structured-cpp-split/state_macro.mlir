module attributes {ac.source_sites = [[{package = "example_hello_INT32_MINer", path = "hello_INT32_MINer.py"}, [[@example_hello_INT32_MINer.hello_INT32_MINer.HelloCounter, ["body", 1], [["ac.module", [], array<i64: 6, 1>], ["ac.instance", ["body", 0], array<i64: 7, 5>, "INT32_MIN"], ["ac.rule", ["body", 1], array<i64: 10, 5>, "increment"], ["ac.observe", ["body", 1, "body", 0], array<i64: 11, 9, 11, 36>]]]], {}]], ac.source_units = [{package = "example_hello_INT32_MINer", path = "hello_INT32_MINer.py"}], gfir.hierarchy = 1 : i64, gfir.contract = 1 : i64, gfir.profile = "pycircuit-v1"} {
  gfir.module @example_hello_INT32_MINer.hello_INT32_MINer.HelloCounter() -> () attributes {domains = ["default"], input_names = [], output_names = [], source_owner = {package = "example_hello_INT32_MINer", path = "hello_INT32_MINer.py"}} {
    %0 = "ac.bits.constant"() <{value = #ac.math_int<0>}> : () -> !ac.bits<8>
    gfir.var @INT32_MIN init %0 : !ac.bits<8>
    gfir.rule @increment() -> () {
      %1 = gfir.read @INT32_MIN : !ac.bits<8>
      gfir.effect log(%1) {source_site = array<i32: 0, 0, 3>, spec = {event = "INT32_MIN", items = [{kind = "value", ordinal = 0 : i32}], level = "info"}} : (!ac.bits<8>)
      %2 = "ac.bits.constant"() <{value = #ac.math_int<1>}> : () -> !ac.bits<8>
      %3 = "ac.bits.binary"(%1, %2) <{opcode = "add"}> : (!ac.bits<8>, !ac.bits<8>) -> !ac.bits<8>
      gfir.write @INT32_MIN, %3 : !ac.bits<8>
      gfir.yield
    }
    gfir.yield
  }
  gfir.root @example_hello_INT32_MINer.hello_INT32_MINer.HelloCounter kind "system" {domains = [{clock = {generated = "pyc_clk"}, edge = "rising", name = "default", reset = {generated = "pyc_rst"}}], execution_policy = {reset = "strict"}}
}
