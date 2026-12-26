module attributes {ac.source_sites = [[{package = "example_hello_counter", path = "hello_counter.py"}, [[@example_hello_counter.hello_counter.HelloCounter, ["body", 1], [["ac.module", [], array<i64: 6, 1>], ["ac.instance", ["body", 0], array<i64: 7, 5>, "count"], ["ac.rule", ["body", 1], array<i64: 10, 5>, "increment"], ["ac.observe", ["body", 1, "body", 0], array<i64: 11, 9, 11, 36>]]]], {}]], ac.source_units = [{package = "example_hello_counter", path = "hello_counter.py"}], gfir.hierarchy = 1 : i64, gfir.contract = 1 : i64, gfir.profile = "pycircuit-v1"} {
  gfir.module @example_hello_counter.hello_counter.HelloCounter() -> () attributes {domains = ["default"], input_names = [], output_names = [], source_owner = {package = "example_hello_counter", path = "hello_counter.py"}} {
    %0 = "ac.bits.constant"() <{value = #ac.math_int<0>}> : () -> !ac.bits<8>
    gfir.var @count init %0 : !ac.bits<8>
    %2 = "ac.bits.constant"() <{value = #ac.math_int<0>}> : () -> !ac.bits<1>
    gfir.var @flag init %2 : !ac.bits<1>
    gfir.rule @increment() -> () {
      %3 = gfir.read @flag : !ac.bits<1>
      %4 = gfir.read @count : !ac.bits<8>
      gfir.effect log(%3, %4) {source_site = array<i32: 0, 0, 3>, spec = {event = "mixed", items = [{kind = "value", ordinal = 0 : i32}, {kind = "value", ordinal = 1 : i32}], level = "info"}} : (!ac.bits<1>, !ac.bits<8>)
      %5 = "ac.bits.constant"() <{value = #ac.math_int<1>}> : () -> !ac.bits<1>
      %6 = "ac.bits.binary"(%3, %5) <{opcode = "add"}> : (!ac.bits<1>, !ac.bits<1>) -> !ac.bits<1>
      gfir.write @flag, %6 : !ac.bits<1>
      %7 = "ac.bits.constant"() <{value = #ac.math_int<1>}> : () -> !ac.bits<8>
      %8 = "ac.bits.binary"(%4, %7) <{opcode = "add"}> : (!ac.bits<8>, !ac.bits<8>) -> !ac.bits<8>
      gfir.write @count, %8 : !ac.bits<8>
      gfir.yield
    }
    gfir.yield
  }
  gfir.root @example_hello_counter.hello_counter.HelloCounter kind "system" {domains = [{clock = {generated = "pyc_clk"}, edge = "rising", name = "default", reset = {generated = "pyc_rst"}}], execution_policy = {reset = "strict"}}
}
