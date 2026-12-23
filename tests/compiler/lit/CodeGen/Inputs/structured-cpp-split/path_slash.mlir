module attributes {ac.source_sites = [[{package = "example_hello_counter", path = "hello_counter.py"}, [[@example_hello_counter.hello_counter.HelloCounter, ["body", 1], [["ac.module", [], array<i64: 6, 1>], ["ac.instance", ["body", 0], array<i64: 7, 5>, "count"], ["ac.rule", ["body", 1], array<i64: 10, 5>, "increment"], ["ac.observe", ["body", 1, "body", 0], array<i64: 11, 9, 11, 36>]]]], {}]], ac.source_units = [{package = "example_hello_counter", path = "hello_counter.py"}], gfir.hierarchy = 1 : i64, gfir.contract = 1 : i64, gfir.profile = "pycircuit-v1"} {
  gfir.module @example_hello_counter.hello_counter.HelloCounter() -> () attributes {domains = ["default"], input_names = [], output_names = [], source_owner = {package = "example_hello_counter", path = "hello_counter.py"}} {
    %0 = "ac.bits.constant"() <{value = #ac.math_int<0>}> : () -> !ac.bits<8>
    gfir.var @count init %0 : !ac.bits<8>
    gfir.rule @increment() -> () {
      %1 = gfir.read @count : !ac.bits<8>
      gfir.effect log(%1) {source_site = array<i32: 0, 0, 3>, spec = {event = "count", items = [{kind = "value", ordinal = 0 : i32}], level = "info"}} : (!ac.bits<8>)
      %2 = "ac.bits.constant"() <{value = #ac.math_int<1>}> : () -> !ac.bits<8>
      %3 = "ac.bits.binary"(%1, %2) <{opcode = "add"}> : (!ac.bits<8>, !ac.bits<8>) -> !ac.bits<8>
      gfir.write @count, %3 : !ac.bits<8>
      gfir.yield
    }
    gfir.yield
  }
  gfir.module @example_hello_counter.hello_counter.Mid() -> () attributes {domains = ["default"], input_names = [], output_names = [], source_owner = {package = "example_hello_counter", path = "hello_counter.py"}} {
    gfir.instance @y of @example_hello_counter.hello_counter.HelloCounter
    gfir.call @y() : () -> ()
    gfir.yield
  }
  gfir.module @example_hello_counter.hello_counter.Root() -> () attributes {domains = ["default"], input_names = [], output_names = [], source_owner = {package = "example_hello_counter", path = "hello_counter.py"}} {
    gfir.instance @x of @example_hello_counter.hello_counter.Mid
    gfir.call @x() : () -> ()
    gfir.instance @"x/y" of @example_hello_counter.hello_counter.HelloCounter
    gfir.call @"x/y"() : () -> ()
    gfir.yield
  }
  gfir.root @example_hello_counter.hello_counter.Root kind "system" {domains = [{clock = {generated = "pyc_clk"}, edge = "rising", name = "default", reset = {generated = "pyc_rst"}}], execution_policy = {reset = "strict"}}
}
