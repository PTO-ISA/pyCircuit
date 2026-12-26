// A zero result is absent, then present. Another Rule writes ticks every
// cycle, and held only when allow is false. The third sample observes state.
module attributes {ac.source_units = [{package = "zero", path = "bench.py"}], gfir.contract = 1 : i64, gfir.hierarchy = 1 : i64, gfir.profile = "pycircuit-v1"} {
  gfir.module @zero.bench.Producer(%allow: !ac.bits<1>) -> () attributes {domains = ["default"], input_names = ["allow"], output_names = [], source_owner = {package = "zero", path = "bench.py"}} {
    // A write Method may have no caller in this particular design.
    %zero = "ac.bits.constant"() <{value = #ac.math_int<0>}> : () -> !ac.bits<8>
    gfir.var @payload init %zero : !ac.bits<8>
    gfir.method @set(%value: !ac.bits<8>) -> () {
      gfir.write @payload, %value : !ac.bits<8>
      gfir.yield
    }
    gfir.rule @offer(%gate = %allow : !ac.bits<1>) -> (!ac.bits<8>) {
      gfir.guard %gate : !ac.bits<1>
      %data = gfir.read @payload : !ac.bits<8>
      gfir.yield %data : !ac.bits<8>
    }
    %payload = gfir.result @offer[0] : !ac.bits<8>
    gfir.rule @consume(%data = %payload : !ac.bits<8>) -> (!ac.bits<8>) {
      gfir.yield %data : !ac.bits<8>
    }
    gfir.yield
  }
  gfir.module @zero.bench.Bench() -> () attributes {domains = ["default"], input_names = [], output_names = [], source_owner = {package = "zero", path = "bench.py"}} {
    %off = "ac.bits.constant"() <{value = #ac.math_int<0>}> : () -> !ac.bits<1>
    %z = "ac.bits.constant"() <{value = #ac.math_int<0>}> : () -> !ac.bits<8>
    gfir.var @allow init %off : !ac.bits<1>
    gfir.var @ticks init %z : !ac.bits<8>
    gfir.var @held init %z : !ac.bits<8>
    %allow = gfir.read @allow : !ac.bits<1>
    gfir.instance @producer of @zero.bench.Producer
    gfir.call @producer(%allow) : (!ac.bits<1>) -> ()
    gfir.rule @advance() -> (!ac.bits<8>) {
      %prior = gfir.read @ticks : !ac.bits<8>
      %one = "ac.bits.constant"() <{value = #ac.math_int<1>}> : () -> !ac.bits<8>
      %next = "ac.bits.binary"(%prior, %one) <{opcode = "add"}> : (!ac.bits<8>, !ac.bits<8>) -> !ac.bits<8>
      gfir.write @ticks, %next : !ac.bits<8>
      %gate = gfir.read @allow : !ac.bits<1>
      %inverted = "ac.bits.unary"(%gate) <{opcode = "not"}> : (!ac.bits<1>) -> !ac.bits<1>
      gfir.write @allow, %inverted : !ac.bits<1>
      gfir.if %inverted : !ac.bits<1> -> () {
        gfir.write @held, %next : !ac.bits<8>
        gfir.yield
      } else {
        gfir.yield
      }
      gfir.yield %prior : !ac.bits<8>
    }
    gfir.rule @inspect() -> (!ac.bits<8>) {
      %prior = gfir.read @held : !ac.bits<8>
      gfir.yield %prior : !ac.bits<8>
    }
    gfir.yield
  }
  gfir.root @zero.bench.Bench kind "system" {domains = [{clock = {generated = "pyc_clk"}, edge = "rising", name = "default", reset = {generated = "pyc_rst"}}], execution_policy = {reset = "strict"}}
}
