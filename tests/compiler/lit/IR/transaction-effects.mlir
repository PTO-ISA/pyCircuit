// RUN: %pycircuit_opt %s | %FileCheck %s
// Equal inputs at two instance sites still identify separate state owners.
#extent = #ac.static_expr<{kind = "literal", value = {kind = "integer", value = #ac.math_int<2>}, origin = {site = {definition = @effects.transaction.Counter, ast_path = []}, expansion = []}, location = {path = "transaction.py", line = 1 : i64, column = 1 : i64, end_line = 1 : i64, end_column = 2 : i64}}>
!bit = !ac.bits<1>
!byte = !ac.bits<8>
!lanes = !ac.table<[#extent], !byte>
!packet = !ac.struct<"effects.transaction.Packet">
!state = !ac.state<!packet>
!counter = !ac.module_ref<@effects.transaction.Counter>
module attributes {ac.source_owner = {package = "effects", path = "transaction.py"}, sac.unit_kind = "implementation", sac.stage = "source"} {
  ac.struct "effects.transaction.Packet" fields [{name = "lanes", type = !lanes}]
  sac.module @effects.transaction.Counter() -> ()
      attributes {input_names = [], output_names = [], domains = ["default"]} {
    %zero = "ac.bits.constant"() <{value = #ac.math_int<0>}> : () -> !byte
    %tuple = "ac.table.splat"(%zero) {shape = [#extent]} : (!byte) -> !lanes
    %initial = "ac.struct.create"(%tuple) : (!lanes) -> !packet
    %packet = sac.state @packet init %initial : !packet
    sac.method @add(%delta: !byte, %slot: !bit) [%owner = %packet : !state] -> (!byte) {
      %old = sac.load %owner["lanes"][%slot : !bit] : (!state) -> !byte
      %next = "ac.bits.binary"(%old, %delta) {opcode = "add"} : (!byte, !byte) -> !byte
      sac.store %owner["lanes"][%slot : !bit], %next : (!state, !byte) -> ()
      sac.yield %old : !byte
    }
    sac.method @relay(%delta: !byte, %slot: !bit) -> (!byte) {
      %value = sac.call self["add"](%delta, %slot) : (!byte, !bit) -> (!byte)
      sac.yield %value : !byte
    }
    sac.yield
  }
  sac.module @effects.transaction.Root(%seed: !byte, %slot: !bit) -> (!byte)
      attributes {input_names = ["seed", "slot"], output_names = ["result"], domains = ["default"]} {
    %left = sac.instance @left of @effects.transaction.Counter()
    %right = sac.instance @right of @effects.transaction.Counter()
    sac.rule @step() [%a = %left : !counter, %b = %right : !counter, %delta = %seed : !byte, %index = %slot : !bit] -> (!byte) {
      %old = sac.call %a["relay"](%delta, %index) : (!counter, !byte, !bit) -> (!byte)
      %again = sac.call %a["add"](%delta, %index) : (!counter, !byte, !bit) -> (!byte)
      %answer = sac.call %b["add"](%delta, %index) : (!counter, !byte, !bit) -> (!byte)
      sac.yield %answer : !byte
    }
    %answer = sac.result @step[0] : !byte
    sac.yield %answer : !byte
  }
}

// CHECK: sac.state @packet
// CHECK: sac.method @add
// CHECK: sac.load %{{.+}}["lanes"][
// CHECK: sac.store %{{.+}}["lanes"][
// CHECK: sac.method @relay
// CHECK: sac.call self["add"]
// CHECK: %[[LEFT:.+]] = sac.instance @left
// CHECK: %[[RIGHT:.+]] = sac.instance @right
// CHECK: sac.rule @step() [%[[A:.+]] = %[[LEFT]]
// CHECK-SAME: %[[B:.+]] = %[[RIGHT]]
// CHECK: sac.call %[[A]]["relay"]
// CHECK: sac.call %[[A]]["add"]
// CHECK: sac.call %[[B]]["add"]
