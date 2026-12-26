// RUN: %pycircuit_opt %s --gfir-reuse-reads --gfir-verify | %FileCheck %s --implicit-check-not=raw_status

// Two stages share a FIFO definition. Only the status lanes of the same
// instance can share a query. The handshake calls drive both physical queues
// even though none of their results are used.
// CHECK-LABEL: gfir.module @pipeline.Top
// CHECK: %[[A:[0-9]+]]:3 = gfir.call @first["raw_status"]()
// CHECK: %[[B:[0-9]+]]:3 = gfir.call @second["raw_status"]()
// CHECK: gfir.call @first["raw_in"]
// CHECK: gfir.call @first["raw_out"](%[[B]]#0)
// CHECK: gfir.call @second["raw_in"](%[[A]]#1, %[[A]]#2)
// CHECK: gfir.call @second["raw_out"]
// CHECK: gfir.yield %[[A]]#0, %[[B]]#1, %[[B]]#2

!bit = !ac.bits<1>
!byte = !ac.bits<8>
module attributes {ac.source_units = [{package = "", path = "pipeline.py"}],
                   gfir.contract = 1 : i64, gfir.hierarchy = 1 : i64, gfir.profile = "pycircuit-v1"} {
  gfir.primitive @Slot native "fifo" version 1
      {depth = 1 : i64, element = !byte, latency = 1 : i64, ready_policy = "downstream_pop"}
  gfir.module @pipeline.Top(%offer: !bit, %data: !byte, %take: !bit) -> (!bit, !bit, !byte)
      attributes {domains = ["default"], source_owner = {package = "", path = "pipeline.py"},
                  input_names = ["offer", "data", "take"], output_names = ["ready", "valid", "head"]} {
    gfir.instance @first of @Slot
    gfir.instance @second of @Slot
    %ready:3 = gfir.call @first["raw_status"]() : () -> (!bit, !bit, !byte)
    %next:3 = gfir.call @second["raw_status"]() : () -> (!bit, !bit, !byte)
    %a = gfir.call @first["raw_in"](%offer, %data) : (!bit, !byte) -> !bit
    %b:2 = gfir.call @first["raw_out"](%next#0) : (!bit) -> (!bit, !byte)
    %valid:3 = gfir.call @first["raw_status"]() : () -> (!bit, !bit, !byte)
    %head:3 = gfir.call @first["raw_status"]() : () -> (!bit, !bit, !byte)
    %c = gfir.call @second["raw_in"](%valid#1, %head#2) : (!bit, !byte) -> !bit
    %d:2 = gfir.call @second["raw_out"](%take) : (!bit) -> (!bit, !byte)
    gfir.yield %ready#0, %next#1, %next#2 : !bit, !bit, !byte
  }
  gfir.root @pipeline.Top kind "module" {
    domains = [{clock = {generated = "pyc_clk"}, edge = "rising", name = "default", reset = {generated = "pyc_rst"}}],
    execution_policy = {reset = "strict"}
  }
}
