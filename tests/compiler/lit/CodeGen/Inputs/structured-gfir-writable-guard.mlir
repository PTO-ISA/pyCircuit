// The guarded writes conflict at owner.shared, not at the two output bindings.
// Only gate and payload are SSA operands. The call signature includes out.
module attributes {ac.source_units = [{package = "writers", path = "bench.py"}], gfir.contract = 1 : i64, gfir.hierarchy = 1 : i64, gfir.profile = "pycircuit-v1"} {
  gfir.module @writers.bench.Owner() -> () attributes {domains = ["default"], input_names = [], output_names = [], source_owner = {package = "writers", path = "bench.py"}} {
    %off = "ac.bits.constant"() <{value = #ac.math_int<0>}> : () -> !ac.bits<1>
    gfir.var @shared init %off : !ac.bits<1>
    gfir.method @put(%out: !ac.bits<8>, %gate: !ac.bits<1>, %payload: !ac.bits<1>) -> () attributes {writable = {out = 0 : i64}} {
      gfir.guard %gate : !ac.bits<1>
      %data = "ac.bits.constant"() <{value = #ac.math_int<1>}> : () -> !ac.bits<8>
      gfir.write @shared, %payload : !ac.bits<1>
      gfir.write @out, %data : !ac.bits<8>
      gfir.yield
    }
    gfir.yield
  }
  gfir.module @writers.bench.Bench() -> () attributes {domains = ["default"], input_names = [], output_names = [], source_owner = {package = "writers", path = "bench.py"}} {
    %on = "ac.bits.constant"() <{value = #ac.math_int<1>}> : () -> !ac.bits<1>
    %zero = "ac.bits.constant"() <{value = #ac.math_int<0>}> : () -> !ac.bits<8>
    gfir.var @enable init %on : !ac.bits<1>
    gfir.var @count_a init %zero : !ac.bits<8>
    gfir.var @count_b init %zero : !ac.bits<8>
    gfir.instance @owner of @writers.bench.Owner
    gfir.call @owner() : () -> ()
    gfir.rule @a() -> () {
      %e = gfir.read @enable : !ac.bits<1>
      %ne = "ac.bits.unary"(%e) <{opcode = "not"}> : (!ac.bits<1>) -> !ac.bits<1>
      gfir.call @owner["put"](%e, %ne) bindings(0 = @count_a) : (!ac.bits<8>, !ac.bits<1>, !ac.bits<1>) -> ()
      gfir.yield
    }
    gfir.rule @b() -> () {
      %e = gfir.read @enable : !ac.bits<1>
      gfir.call @owner["put"](%e, %e) bindings(0 = @count_b) : (!ac.bits<8>, !ac.bits<1>, !ac.bits<1>) -> ()
      gfir.yield
    }
    gfir.yield
  }
  gfir.root @writers.bench.Bench kind "system" {domains = [{clock = {generated = "pyc_clk"}, edge = "rising", name = "default", reset = {generated = "pyc_rst"}}], execution_policy = {reset = "strict"}}
}
