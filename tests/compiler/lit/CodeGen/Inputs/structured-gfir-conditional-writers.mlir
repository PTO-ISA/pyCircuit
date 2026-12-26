// Both Rules always advance their own counter. Only the writes to shared are
// exclusive. Each Rule reads the same pre-state enable through its own SSA value.
// Flip enable after the first use so neither arm is permanently disabled.
module attributes {ac.source_units = [{package = "writers", path = "bench.py"}], gfir.contract = 1 : i64, gfir.hierarchy = 1 : i64, gfir.profile = "pycircuit-v1"} {
  gfir.module @writers.bench.Bench() -> () attributes {domains = ["default"], input_names = [], output_names = [], source_owner = {package = "writers", path = "bench.py"}} {
    %off = "ac.bits.constant"() <{value = #ac.math_int<0>}> : () -> !ac.bits<1>
    %zero = "ac.bits.constant"() <{value = #ac.math_int<0>}> : () -> !ac.bits<8>
    gfir.var @enable init %off : !ac.bits<1>
    gfir.var @count_a init %zero : !ac.bits<8>
    gfir.var @count_b init %zero : !ac.bits<8>
    gfir.var @shared init %zero : !ac.bits<8>
    gfir.rule @rule_a() -> () {
      %a = gfir.read @count_a : !ac.bits<8>
      %one_a = "ac.bits.constant"() <{value = #ac.math_int<1>}> : () -> !ac.bits<8>
      %next_a = "ac.bits.binary"(%a, %one_a) <{opcode = "add"}> : (!ac.bits<8>, !ac.bits<8>) -> !ac.bits<8>
      gfir.write @count_a, %next_a : !ac.bits<8>
      %initial = gfir.read @enable : !ac.bits<1>
      gfir.if %initial : !ac.bits<1> -> () {
        gfir.write @shared, %one_a : !ac.bits<8>
        gfir.yield
      } else {
        gfir.yield
      }
      %toggle = "ac.bits.unary"(%initial) <{opcode = "not"}> : (!ac.bits<1>) -> !ac.bits<1>
      gfir.write @enable, %toggle : !ac.bits<1>
      gfir.yield
    }
    gfir.rule @rule_b() -> () {
      %b = gfir.read @count_b : !ac.bits<8>
      %one_b = "ac.bits.constant"() <{value = #ac.math_int<1>}> : () -> !ac.bits<8>
      %next_b = "ac.bits.binary"(%b, %one_b) <{opcode = "add"}> : (!ac.bits<8>, !ac.bits<8>) -> !ac.bits<8>
      gfir.write @count_b, %next_b : !ac.bits<8>
      %enabled = gfir.read @enable : !ac.bits<1>
      %disabled = "ac.bits.unary"(%enabled) <{opcode = "not"}> : (!ac.bits<1>) -> !ac.bits<1>
      gfir.if %disabled : !ac.bits<1> -> () {
        %two = "ac.bits.constant"() <{value = #ac.math_int<2>}> : () -> !ac.bits<8>
        gfir.write @shared, %two : !ac.bits<8>
        gfir.yield
      } else {
        gfir.yield
      }
      gfir.yield
    }
    gfir.yield
  }
  gfir.root @writers.bench.Bench kind "system" {domains = [{clock = {generated = "pyc_clk"}, edge = "rising", name = "default", reset = {generated = "pyc_rst"}}], execution_policy = {reset = "strict"}}
}
