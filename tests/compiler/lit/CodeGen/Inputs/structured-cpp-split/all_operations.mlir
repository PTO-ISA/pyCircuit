// Every value operation the split-file C++ route admits, each used once in
// one Rule of one module: not, add, sub, mul, udiv, urem, bit_and, bit_or,
// bit_xor, shl, lshr, ashr, the ten comparisons, select, concat, extract and
// the three resize modes. The Rule logs all 27 results, then stores the sum as
// the next count. The expected log values are written in
// structured-gfir-cpp-split-operations.test. They are hand-written two's
// complement arithmetic over the base 240 and the cycle's count, not read
// from any implementation.
#low0 = #ac.static_expr<{kind = "literal", value = {kind = "integer", value = #ac.math_int<0>}, origin = {site = {definition = @example_all_operations.all_operations.AllOperations, ast_path = []}, expansion = []}, location = {path = "all_operations.py", line = 1 : i64, column = 1 : i64, end_line = 1 : i64, end_column = 2 : i64}}>
#low4 = #ac.static_expr<{kind = "literal", value = {kind = "integer", value = #ac.math_int<4>}, origin = {site = {definition = @example_all_operations.all_operations.AllOperations, ast_path = []}, expansion = []}, location = {path = "all_operations.py", line = 1 : i64, column = 1 : i64, end_line = 1 : i64, end_column = 2 : i64}}>

module attributes {ac.source_sites = [[{package = "example_all_operations", path = "all_operations.py"}, [[@example_all_operations.all_operations.AllOperations, ["body", 1], [["ac.module", [], array<i64: 6, 1>], ["ac.instance", ["body", 0], array<i64: 7, 5>, "count"], ["ac.rule", ["body", 1], array<i64: 10, 5>, "step"], ["ac.observe", ["body", 1, "body", 0], array<i64: 11, 9, 11, 36>]]]], {}]], ac.source_units = [{package = "example_all_operations", path = "all_operations.py"}], gfir.hierarchy = 1 : i64, gfir.contract = 1 : i64, gfir.profile = "pycircuit-v1"} {
  gfir.module @example_all_operations.all_operations.AllOperations() -> () attributes {domains = ["default"], input_names = [], output_names = [], source_owner = {package = "example_all_operations", path = "all_operations.py"}} {
    %count_init = "ac.bits.constant"() <{value = #ac.math_int<0>}> : () -> !ac.bits<8>
    gfir.var @count init %count_init : !ac.bits<8>
    gfir.rule @step() -> () {
      %count = gfir.read @count : !ac.bits<8>
      %base = "ac.bits.constant"() <{value = #ac.math_int<240>}> : () -> !ac.bits<8>
      %one = "ac.bits.constant"() <{value = #ac.math_int<1>}> : () -> !ac.bits<8>
      %three = "ac.bits.constant"() <{value = #ac.math_int<3>}> : () -> !ac.bits<8>
      %sixty = "ac.bits.constant"() <{value = #ac.math_int<60>}> : () -> !ac.bits<8>
      %fifteen = "ac.bits.constant"() <{value = #ac.math_int<15>}> : () -> !ac.bits<8>
      %two_hundred_fifty_five = "ac.bits.constant"() <{value = #ac.math_int<255>}> : () -> !ac.bits<8>
      %four = "ac.bits.constant"() <{value = #ac.math_int<4>}> : () -> !ac.bits<8>
      %v_not = "ac.bits.unary"(%base) {opcode = "not"} : (!ac.bits<8>) -> !ac.bits<8>
      %v_add = "ac.bits.binary"(%count, %one) <{opcode = "add"}> : (!ac.bits<8>, !ac.bits<8>) -> !ac.bits<8>
      %v_sub = "ac.bits.binary"(%base, %count) <{opcode = "sub"}> : (!ac.bits<8>, !ac.bits<8>) -> !ac.bits<8>
      %v_mul = "ac.bits.binary"(%count, %three) <{opcode = "mul"}> : (!ac.bits<8>, !ac.bits<8>) -> !ac.bits<8>
      %v_div = "ac.bits.binary"(%base, %three) <{opcode = "udiv"}> : (!ac.bits<8>, !ac.bits<8>) -> !ac.bits<8>
      %v_rem = "ac.bits.binary"(%base, %three) <{opcode = "urem"}> : (!ac.bits<8>, !ac.bits<8>) -> !ac.bits<8>
      %v_and = "ac.bits.binary"(%base, %sixty) <{opcode = "and"}> : (!ac.bits<8>, !ac.bits<8>) -> !ac.bits<8>
      %v_or = "ac.bits.binary"(%base, %fifteen) <{opcode = "or"}> : (!ac.bits<8>, !ac.bits<8>) -> !ac.bits<8>
      %v_xor = "ac.bits.binary"(%base, %two_hundred_fifty_five) <{opcode = "xor"}> : (!ac.bits<8>, !ac.bits<8>) -> !ac.bits<8>
      %v_shl = "ac.bits.binary"(%base, %four) <{opcode = "shl"}> : (!ac.bits<8>, !ac.bits<8>) -> !ac.bits<8>
      %v_lshr = "ac.bits.binary"(%base, %four) <{opcode = "lshr"}> : (!ac.bits<8>, !ac.bits<8>) -> !ac.bits<8>
      %v_ashr = "ac.bits.binary"(%base, %four) <{opcode = "ashr"}> : (!ac.bits<8>, !ac.bits<8>) -> !ac.bits<8>
      %c_eq = "ac.bits.compare"(%count, %base) {predicate = "eq"} : (!ac.bits<8>, !ac.bits<8>) -> !ac.bits<1>
      %c_ne = "ac.bits.compare"(%count, %base) {predicate = "ne"} : (!ac.bits<8>, !ac.bits<8>) -> !ac.bits<1>
      %c_ult = "ac.bits.compare"(%count, %base) {predicate = "ult"} : (!ac.bits<8>, !ac.bits<8>) -> !ac.bits<1>
      %c_ule = "ac.bits.compare"(%count, %base) {predicate = "ule"} : (!ac.bits<8>, !ac.bits<8>) -> !ac.bits<1>
      %c_ugt = "ac.bits.compare"(%count, %base) {predicate = "ugt"} : (!ac.bits<8>, !ac.bits<8>) -> !ac.bits<1>
      %c_uge = "ac.bits.compare"(%count, %base) {predicate = "uge"} : (!ac.bits<8>, !ac.bits<8>) -> !ac.bits<1>
      %c_slt = "ac.bits.compare"(%base, %count) {predicate = "slt"} : (!ac.bits<8>, !ac.bits<8>) -> !ac.bits<1>
      %c_sle = "ac.bits.compare"(%base, %count) {predicate = "sle"} : (!ac.bits<8>, !ac.bits<8>) -> !ac.bits<1>
      %c_sgt = "ac.bits.compare"(%base, %count) {predicate = "sgt"} : (!ac.bits<8>, !ac.bits<8>) -> !ac.bits<1>
      %c_sge = "ac.bits.compare"(%base, %count) {predicate = "sge"} : (!ac.bits<8>, !ac.bits<8>) -> !ac.bits<1>
      %v_select = "ac.bits.select"(%c_ugt, %two_hundred_fifty_five, %v_add) : (!ac.bits<1>, !ac.bits<8>, !ac.bits<8>) -> !ac.bits<8>
      %v_hi = "ac.bits.extract"(%base) {low = #low4} : (!ac.bits<8>) -> !ac.bits<4>
      %v_lo = "ac.bits.extract"(%base) {low = #low0} : (!ac.bits<8>) -> !ac.bits<4>
      %v_concat = "ac.bits.concat"(%v_hi, %base) : (!ac.bits<4>, !ac.bits<8>) -> !ac.bits<12>
      %v_trunc = "ac.bits.resize"(%v_concat) {mode = "trunc"} : (!ac.bits<12>) -> !ac.bits<8>
      %v_zext = "ac.bits.resize"(%v_lo) {mode = "zext"} : (!ac.bits<4>) -> !ac.bits<8>
      %v_sext = "ac.bits.resize"(%v_hi) {mode = "sext"} : (!ac.bits<4>) -> !ac.bits<8>
      gfir.effect log(%v_not, %v_add, %v_sub, %v_mul, %v_div, %v_rem, %v_and, %v_or, %v_xor, %v_shl, %v_lshr, %v_ashr, %c_eq, %c_ne, %c_ult, %c_ule, %c_ugt, %c_uge, %c_slt, %c_sle, %c_sgt, %c_sge, %v_select, %v_concat, %v_trunc, %v_zext, %v_sext) {source_site = array<i32: 0, 0, 3>, spec = {event = "operations", items = [{kind = "value", ordinal = 0 : i32}, {kind = "value", ordinal = 1 : i32}, {kind = "value", ordinal = 2 : i32}, {kind = "value", ordinal = 3 : i32}, {kind = "value", ordinal = 4 : i32}, {kind = "value", ordinal = 5 : i32}, {kind = "value", ordinal = 6 : i32}, {kind = "value", ordinal = 7 : i32}, {kind = "value", ordinal = 8 : i32}, {kind = "value", ordinal = 9 : i32}, {kind = "value", ordinal = 10 : i32}, {kind = "value", ordinal = 11 : i32}, {kind = "value", ordinal = 12 : i32}, {kind = "value", ordinal = 13 : i32}, {kind = "value", ordinal = 14 : i32}, {kind = "value", ordinal = 15 : i32}, {kind = "value", ordinal = 16 : i32}, {kind = "value", ordinal = 17 : i32}, {kind = "value", ordinal = 18 : i32}, {kind = "value", ordinal = 19 : i32}, {kind = "value", ordinal = 20 : i32}, {kind = "value", ordinal = 21 : i32}, {kind = "value", ordinal = 22 : i32}, {kind = "value", ordinal = 23 : i32}, {kind = "value", ordinal = 24 : i32}, {kind = "value", ordinal = 25 : i32}, {kind = "value", ordinal = 26 : i32}], level = "info"}} : (!ac.bits<8>, !ac.bits<8>, !ac.bits<8>, !ac.bits<8>, !ac.bits<8>, !ac.bits<8>, !ac.bits<8>, !ac.bits<8>, !ac.bits<8>, !ac.bits<8>, !ac.bits<8>, !ac.bits<8>, !ac.bits<1>, !ac.bits<1>, !ac.bits<1>, !ac.bits<1>, !ac.bits<1>, !ac.bits<1>, !ac.bits<1>, !ac.bits<1>, !ac.bits<1>, !ac.bits<1>, !ac.bits<8>, !ac.bits<12>, !ac.bits<8>, !ac.bits<8>, !ac.bits<8>)
      gfir.write @count, %v_add : !ac.bits<8>
      gfir.yield
    }
    gfir.yield
  }
  gfir.root @example_all_operations.all_operations.AllOperations kind "system" {domains = [{clock = {generated = "pyc_clk"}, edge = "rising", name = "default", reset = {generated = "pyc_rst"}}], execution_policy = {reset = "strict"}}
}
