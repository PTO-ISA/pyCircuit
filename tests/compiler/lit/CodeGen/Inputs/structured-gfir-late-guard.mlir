// A narrow, Queue-free Method returns both the old and proposed values.
// The Writer logs their difference, then checks count through the same reference.
// The guard sees the new value. An independent Rule reads the committed value.
module attributes {ac.source_sites = [[{package = "late", path = "bench.py"}, [[@late.bench.Writer, ["body", 2], [["ac.module", [], array<i64: 10, 1>], ["ac.rule", ["body", 0], array<i64: 12, 5>, "step"], ["ac.observe", ["body", 0, "body", 1], array<i64: 14, 9, 14, 39>]]]], {}]], ac.source_units = [{package = "late", path = "bench.py"}], gfir.contract = 1 : i64, gfir.hierarchy = 1 : i64, gfir.profile = "pycircuit-v1"} {
  gfir.module @late.bench.Counter() -> () attributes {domains = ["default"], input_names = [], output_names = [], source_owner = {package = "late", path = "bench.py"}} {
    %z = "ac.bits.constant"() <{value = #ac.math_int<0>}> : () -> !ac.bits<8>
    gfir.var @count init %z : !ac.bits<8>
    gfir.method @increment() -> (!ac.bits<8>, !ac.bits<8>) {
      %cur = gfir.read @count : !ac.bits<8>
      %one = "ac.bits.constant"() <{value = #ac.math_int<1>}> : () -> !ac.bits<8>
      %inc = "ac.bits.binary"(%cur, %one) <{opcode = "add"}> : (!ac.bits<8>, !ac.bits<8>) -> !ac.bits<8>
      gfir.write @count, %inc : !ac.bits<8>
      gfir.yield %cur, %inc : !ac.bits<8>, !ac.bits<8>
    }
    gfir.method @guarded_read() -> (!ac.bits<8>) {
      %cur = gfir.read @count : !ac.bits<8>
      %one = "ac.bits.constant"() <{value = #ac.math_int<1>}> : () -> !ac.bits<8>
      %ok = "ac.bits.compare"(%cur, %one) <{predicate = "ule"}> : (!ac.bits<8>, !ac.bits<8>) -> !ac.bits<1>
      gfir.guard %ok : !ac.bits<1>
      gfir.yield %cur : !ac.bits<8>
    }
    gfir.method @committed() -> (!ac.bits<8>) {
      %cur = gfir.read @count : !ac.bits<8>
      gfir.yield %cur : !ac.bits<8>
    }
    gfir.yield
  }
  gfir.module @late.bench.Writer() -> () attributes {domains = ["default"], input_names = [], output_names = [], ref_formals = [{name = "counter", target = @late.bench.Counter}], source_owner = {package = "late", path = "bench.py"}} {
    gfir.rule @step() -> (!ac.bits<8>) {
      %before, %proposal = gfir.call ref(@counter)["increment"]() : () -> (!ac.bits<8>, !ac.bits<8>)
      %delta = "ac.bits.binary"(%proposal, %before) <{opcode = "sub"}> : (!ac.bits<8>, !ac.bits<8>) -> !ac.bits<8>
      gfir.effect log(%delta) {source_site = array<i32: 0, 0, 2>, spec = {event = "increment", items = [{kind = "value", ordinal = 0 : i32}], level = "info"}} : (!ac.bits<8>)
      %checked = gfir.call ref(@counter)["guarded_read"]() : () -> !ac.bits<8>
      gfir.yield %checked : !ac.bits<8>
    }
    gfir.yield
  }
  gfir.module @late.bench.Bench() -> () attributes {domains = ["default"], input_names = [], output_names = [], source_owner = {package = "late", path = "bench.py"}} {
    %zero = "ac.bits.constant"() <{value = #ac.math_int<0>}> : () -> !ac.bits<8>
    gfir.var @ticks init %zero : !ac.bits<8>
    gfir.instance @counter of @late.bench.Counter
    gfir.call @counter() : () -> ()
    gfir.instance @writer of @late.bench.Writer {ref_actuals = [{formal = "counter", kind = "local_instance", symbol = @counter}]}
    gfir.call @writer() : () -> ()
    gfir.rule @inspect() -> (!ac.bits<8>) {
      %old = gfir.call @counter["committed"]() : () -> !ac.bits<8>
      %tick = gfir.read @ticks : !ac.bits<8>
      %one = "ac.bits.constant"() <{value = #ac.math_int<1>}> : () -> !ac.bits<8>
      %inc = "ac.bits.binary"(%tick, %one) <{opcode = "add"}> : (!ac.bits<8>, !ac.bits<8>) -> !ac.bits<8>
      gfir.write @ticks, %inc : !ac.bits<8>
      gfir.yield %old : !ac.bits<8>
    }
    gfir.rule @clockvalue() -> (!ac.bits<8>) {
      %old = gfir.read @ticks : !ac.bits<8>
      gfir.yield %old : !ac.bits<8>
    }
    gfir.yield
  }
  gfir.root @late.bench.Bench kind "system" {domains = [{clock = {generated = "pyc_clk"}, edge = "rising", name = "default", reset = {generated = "pyc_rst"}}], execution_policy = {reset = "strict"}}
}
