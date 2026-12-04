// RUN: %pycircuit_opt %s | %FileCheck %s
// Equal inputs at two instance sites still identify separate state owners.
#extent = #ac.static_expr<{kind = "literal", value = {kind = "integer", value = #ac.math_int<2>}, origin = {site = {definition = @effects.transaction.Counter, ast_path = []}, expansion = []}, location = {path = "transaction.py", line = 1 : i64, column = 1 : i64, end_line = 1 : i64, end_column = 2 : i64}}>
!bit = !ac.bits<1>
!byte = !ac.bits<8>
!lanes = !ac.table<[#extent], !byte>
!packet = !ac.struct<"effects.transaction.Packet">
!state = !ac.state<!packet>
!counter = !ac.module_ref<@effects.transaction.Counter>
module attributes {ac.source_owner = {package = "effects", path = "transaction.py"}, ac.source.unit_kind = "implementation", ac.source.stage = "source"} {
  ac.struct "effects.transaction.Packet" fields [{name = "lanes", type = !lanes}]
  ac.source.module @effects.transaction.Counter() -> ()
      attributes {input_names = [], output_names = [], domains = ["default"]} {
    %zero = "ac.bits.constant"() <{value = #ac.math_int<0>}> : () -> !byte
    %tuple = "ac.table.splat"(%zero) {shape = [#extent]} : (!byte) -> !lanes
    %initial = "ac.struct.create"(%tuple) : (!lanes) -> !packet
    %packet = ac.source.state @packet init %initial : !packet
    ac.source.method @add(%delta: !byte, %slot: !bit) [%owner = %packet : !state] -> (!byte) {
      %old = ac.source.load %owner["lanes"][%slot : !bit] : (!state) -> !byte
      %next = "ac.bits.binary"(%old, %delta) {opcode = "add"} : (!byte, !byte) -> !byte
      ac.source.store %owner["lanes"][%slot : !bit], %next : (!state, !byte) -> ()
      ac.source.yield %old : !byte
    }
    ac.source.method @relay(%delta: !byte, %slot: !bit) -> (!byte) {
      %value = ac.source.call self["add"](%delta, %slot) : (!byte, !bit) -> (!byte)
      ac.source.yield %value : !byte
    }
    ac.source.yield
  }
  ac.source.module @effects.transaction.Root(%seed: !byte, %slot: !bit) -> (!byte)
      attributes {input_names = ["seed", "slot"], output_names = ["result"], domains = ["default"]} {
    %left = ac.source.instance @left of @effects.transaction.Counter()
    %right = ac.source.instance @right of @effects.transaction.Counter()
    ac.source.rule @step() [%a = %left : !counter, %b = %right : !counter, %delta = %seed : !byte, %index = %slot : !bit] -> (!byte) {
      %old = ac.source.call %a["relay"](%delta, %index) : (!counter, !byte, !bit) -> (!byte)
      %again = ac.source.call %a["add"](%delta, %index) : (!counter, !byte, !bit) -> (!byte)
      %answer = ac.source.call %b["add"](%delta, %index) : (!counter, !byte, !bit) -> (!byte)
      ac.source.yield %answer : !byte
    }
    %answer = ac.source.result @step[0] : !byte
    ac.source.yield %answer : !byte
  }
}

// CHECK: ac.source.state @packet
// CHECK: ac.source.method @add
// CHECK: ac.source.load %{{.+}}["lanes"][
// CHECK: ac.source.store %{{.+}}["lanes"][
// CHECK: ac.source.method @relay
// CHECK: ac.source.call self["add"]
// CHECK: %[[LEFT:.+]] = ac.source.instance @left
// CHECK: %[[RIGHT:.+]] = ac.source.instance @right
// CHECK: ac.source.rule @step(){{ *}}[%[[A:.+]] = %[[LEFT]]
// CHECK-SAME: %[[B:.+]] = %[[RIGHT]]
// CHECK: ac.source.call %[[A]]["relay"]
// CHECK: ac.source.call %[[A]]["add"]
// CHECK: ac.source.call %[[B]]["add"]
