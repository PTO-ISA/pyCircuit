module attributes {ac.source_sites = [[{package = "example_hier_counter", path = "hier_counter.py"}, [[@example_hier_counter.hier_counter.Counter, ["body", 2], [["ac.module", [], array<i64: 12, 1>], ["ac.instance", ["body", 0], array<i64: 13, 5>, "count"], ["ac.rule", ["body", 1], array<i64: 16, 5>, "increment"]]], [@example_hier_counter.hier_counter.HierCounter, ["body", 3], [["ac.module", [], array<i64: 25, 1>], ["ac.instance", ["body", 0, "value"], array<i64: 26, 12>, "fast"], ["ac.instance", ["body", 1, "value"], array<i64: 27, 12>, "slow"], ["ac.rule", ["body", 2], array<i64: 30, 5>, "inspect"], ["ac.observe", ["body", 2, "body", 0], array<i64: 31, 9, 31, 59>]]]], {}]], ac.source_units = [{package = "example_hier_counter", path = "hier_counter.py"}], gfir.hierarchy = 1 : i64, gfir.contract = 1 : i64, gfir.profile = "pycircuit-v1"} {
  gfir.module @example_hier_counter.hier_counter.Counter() -> () attributes {domains = ["default"], input_names = [], output_names = [], source_owner = {package = "example_hier_counter", path = "hier_counter.py"}} {
    %0 = "ac.bits.constant"() <{value = #ac.math_int<3>}> : () -> !ac.bits<8>
    gfir.var @count init %0 : !ac.bits<8>
    gfir.rule @increment() -> () {
      %1 = gfir.read @count : !ac.bits<8>
      %2 = "ac.bits.constant"() <{value = #ac.math_int<1>}> : () -> !ac.bits<8>
      %3 = "ac.bits.binary"(%1, %2) <{opcode = "add"}> : (!ac.bits<8>, !ac.bits<8>) -> !ac.bits<8>
      gfir.write @count, %3 : !ac.bits<8>
      gfir.yield
    }
    gfir.method @read() -> (!ac.bits<8>) {
      %1 = gfir.read @count : !ac.bits<8>
      gfir.yield %1 : !ac.bits<8>
    }
    gfir.yield
  }
  gfir.module @example_hier_counter.hier_counter.Branch() -> () attributes {domains = ["default"], input_names = [], output_names = [], source_owner = {package = "example_hier_counter", path = "hier_counter.py"}} {
    gfir.instance @leaf of @example_hier_counter.hier_counter.Counter
    gfir.call @leaf() : () -> ()
    gfir.yield
  }
  gfir.module @example_hier_counter.hier_counter.Mid() -> () attributes {domains = ["default"], input_names = [], output_names = [], source_owner = {package = "example_hier_counter", path = "hier_counter.py"}} {
    gfir.instance @branch of @example_hier_counter.hier_counter.Branch
    gfir.call @branch() : () -> ()
    gfir.method @another() -> (!ac.bits<8>) {
      %1 = "ac.bits.constant"() <{value = #ac.math_int<9>}> : () -> !ac.bits<8>
      gfir.yield %1 : !ac.bits<8>
    }
    gfir.yield
  }
  gfir.module @example_hier_counter.hier_counter.HierCounter() -> () attributes {domains = ["default"], input_names = [], output_names = [], source_owner = {package = "example_hier_counter", path = "hier_counter.py"}} {
    gfir.instance @fast of @example_hier_counter.hier_counter.Mid
    gfir.call @fast() : () -> ()
    gfir.instance @slow of @example_hier_counter.hier_counter.Counter
    gfir.call @slow() : () -> ()
    gfir.rule @inspect() -> () {
      %0 = gfir.call @fast::@branch::@leaf["read"]() : () -> !ac.bits<8>
      %1 = gfir.call @slow["read"]() : () -> !ac.bits<8>
      gfir.effect log(%0, %1) {source_site = array<i32: 0, 1, 4>, spec = {event = "counts", items = [{kind = "value", ordinal = 0 : i32}, {kind = "value", ordinal = 1 : i32}], level = "info"}} : (!ac.bits<8>, !ac.bits<8>)
      gfir.yield
    }
    gfir.yield
  }
  gfir.root @example_hier_counter.hier_counter.HierCounter kind "system" {domains = [{clock = {generated = "pyc_clk"}, edge = "rising", name = "default", reset = {generated = "pyc_rst"}}], execution_policy = {reset = "strict"}}
}
