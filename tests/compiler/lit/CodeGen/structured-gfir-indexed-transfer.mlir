// Top -> Relay -> Sink forwards one packet. An unrelated construction loop
// must not interleave the two hops field by field and split Relay's Work.
// RUN: sed '/^    "gfir.static_for"/,/^    })/d' %s > %t.plain.mlir
// RUN: %pycircuit_emit %t.plain.mlir --input-stage gfir --target cpp > %t.plain.json
// RUN: %python %inputs/unpack_bundle.py %t.plain.json %t.plain
// RUN: %FileCheck %s --input-file=%t.plain/sources/links/Relay.cpp
// RUN: %pycircuit_emit %s --input-stage gfir --target cpp > %t.loop.json
// RUN: %python %inputs/unpack_bundle.py %t.loop.json %t.loop
// RUN: %FileCheck %s --input-file=%t.loop/sources/links/Relay.cpp
// RUN: %pycircuit_emit %s --input-stage gfir --target cpp --no-static-loop-reuse > %t.nofuse.json
// RUN: %python %inputs/unpack_bundle.py %t.nofuse.json %t.nofuse
// RUN: %FileCheck %s --input-file=%t.nofuse/sources/links/Relay.cpp

// CHECK: ::Work(
// CHECK: .input_{{[0-9]+}} = input_{{[0-9]+}};
// CHECK-NOT: ::Work

!byte = !ac.bits<8>
!Packet = !ac.struct<"links.Packet">
module attributes {ac.source_units = [{package = "", path = "links.py"}], gfir.contract = 1 : i64, gfir.hierarchy = 1 : i64, gfir.profile = "pycircuit-v1"} {
  ac.struct "links.Packet" fields [{name = "tag", type = !byte}, {name = "data", type = !byte}, {name = "mask", type = !byte}]
  gfir.module @links.Sink(%packet: !Packet) -> (!Packet)
      attributes {domains = ["default"], input_names = ["packet"], output_names = ["out"], source_owner = {package = "", path = "links.py"}} {
    gfir.yield %packet : !Packet
  }
  gfir.module @links.Relay(%packet: !Packet) -> (!Packet)
      attributes {domains = ["default"], input_names = ["packet"], output_names = ["out"], source_owner = {package = "", path = "links.py"}} {
    gfir.instance @sink of @links.Sink
    %result = gfir.call @sink(%packet) : (!Packet) -> !Packet
    gfir.yield %result : !Packet
  }
  gfir.module @links.Top(%packet: !Packet) -> (!Packet)
      attributes {domains = ["default"], input_names = ["packet"], output_names = ["out"], source_owner = {package = "", path = "links.py"}} {
    "gfir.static_for"() <{index = "i", count = 2 : i64, iter_args = []}> ({
    ^bb0(%i: i64):
      %next = "gfir.static_bind"(%i) <{names = ["i"], active = array<i32: 0, 1>,
          targets = [["name", "next"]], expression = ["Add", ["name", "i"], ["integer", "1"]]}> : (i64) -> i64
      "gfir.static_yield"() <{names = []}> : () -> ()
    }) : () -> ()
    gfir.instance @relay of @links.Relay
    %result = gfir.call @relay(%packet) : (!Packet) -> !Packet
    gfir.yield %result : !Packet
  }
  gfir.root @links.Top kind "module" {domains = [{clock = {generated = "pyc_clk"}, edge = "rising", name = "default", reset = {generated = "pyc_rst"}}], execution_policy = {reset = "strict"}}
}
