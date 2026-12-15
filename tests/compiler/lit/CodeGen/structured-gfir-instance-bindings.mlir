// RUN: %pycircuit_opt %s --gfir-verify -o %t.gfir
// RUN: %pycircuit_opt %t.gfir --gfir-to-hwir --ac-verify-hardware -o %t.hwir
// RUN: %pycircuit_emit %t.gfir --input-stage gfir --target cpp > %t.json
// RUN: %python %inputs/unpack_bundle.py %t.json %t.cpp
// RUN: %cxx -std=c++20 -pthread -DPYC_GFSIM_TWO_STATE -DPYC_GFSIM_SINGLE_EDGE -I%include -I%t.cpp %inputs/structured-gfir-instance-bindings.cpp @%t.cpp/sources.rsp -o %t.exe
// RUN: %t.exe

!bit = !ac.bits<1>
!byte = !ac.bits<8>
#owner = {package = "", path = "neighbors.py"}
module attributes {gfir.contract = 1 : i64} {
  gfir.primitive @Slot native "fifo" version 1
      {element = !byte, depth = 1 : i64, latency = 1 : i64, ready_policy = "local_occupancy"}
  gfir.module @Delta(%head: !byte, %neighbor: !byte) -> (!byte)
      attributes {source_owner = #owner, domains = ["default"],
                  input_names = ["head", "neighbor"], output_names = ["delta"]} {
    gfir.rule @subtract(%a = %head : !byte, %b = %neighbor : !byte) -> (!byte) {
      %d = "ac.bits.binary"(%a, %b) {opcode = "sub"} : (!byte, !byte) -> !byte
      gfir.yield %d : !byte
    }
    %delta = gfir.result @subtract[0] : !byte
    gfir.yield %delta : !byte
  }
  gfir.module @Neighbors(%x: !byte, %y: !byte, %take_left: !bit, %take_right: !bit) -> (!byte, !byte)
      attributes {source_owner = #owner, domains = ["default"],
                  input_names = ["x", "y", "take_left", "take_right"], output_names = ["inner_delta", "outer_delta"]} {
    gfir.instance @left of @Slot
    gfir.instance @right of @Slot
    gfir.instance @inner of @Delta
    gfir.instance @outer of @Delta
    %offer = "ac.bits.constant4"() {pattern = "1"} : () -> !bit
    %boundary = "ac.bits.constant4"() {pattern = "01000000"} : () -> !byte
    %lr = gfir.call @left["raw_in"](%offer, %x) : (!bit, !byte) -> !bit
    %rr = gfir.call @right["raw_in"](%offer, %y) : (!bit, !byte) -> !bit
    %lv, %l = gfir.call @left["raw_out"](%take_left) : (!bit) -> (!bit, !byte)
    %rv, %r = gfir.call @right["raw_out"](%take_right) : (!bit) -> (!bit, !byte)
    // Compare both sides to the same boundary, with opposite orientations.
    %pair = gfir.call @inner(%r, %boundary) : (!byte, !byte) -> !byte
    %edge = gfir.call @outer(%boundary, %l) : (!byte, !byte) -> !byte
    gfir.yield %pair, %edge : !byte, !byte
  }
  gfir.root @Neighbors kind "module" {domains = [
    {name = "default", edge = "rising", clock = {generated = "pyc_clk"}, reset = {generated = "pyc_rst"}}
  ]}
}
