// A complete input and a queued subrecord can move intact. A record made
// from an input and a guarded result must keep independent availability.
// A separate input keeps the permutation contiguous too: a permutation of
// equally sized fields must still not become a direct copy.
// RUN: %pycircuit_opt %s --gfir-verify -o %t.verified.mlir
// RUN: %pycircuit_emit %s --input-stage gfir --target cpp > %t.json
// RUN: %python %inputs/unpack_bundle.py %t.json %t.model
// RUN: %FileCheck %s --input-file=%t.model/sources/links/Top.cpp
// RUN: RTLIB="$(dirname %pycircuit_emit)/../runtime/libpyc6_runtime.a"
// RUN: %cxx -std=c++20 -O2 -Wall -Wextra -Werror -isystem %include -I%t.model %inputs/structured-struct-transfer.cpp @%t.model/sources.rsp "$RTLIB" -pthread -o %t.driver
// RUN: %t.driver

// CHECK-DAG: .input_{{[0-9]+}} = input_0;
// CHECK-DAG: .input_{{[0-9]+}}.flit = value_{{[0-9]+}};
// CHECK-DAG: .input_{{[0-9]+}}.tag = input_3.data;
// CHECK-DAG: .input_{{[0-9]+}}.data = input_3.tag;
// CHECK: auto payload = input_0;

!bit = !ac.bits<1>
!byte = !ac.bits<8>
!Flit = !ac.struct<"links.Flit">
!Ingress = !ac.struct<"links.Ingress">
module attributes {ac.source_units = [{package = "", path = "links.py"}], gfir.contract = 1 : i64, gfir.hierarchy = 1 : i64, gfir.profile = "pycircuit-v1"} {
  ac.struct "links.Flit" fields [{name = "tag", type = !byte}, {name = "data", type = !byte}]
  ac.struct "links.Ingress" fields [{name = "valid", type = !bit}, {name = "flit", type = !Flit}]
  gfir.primitive @Pipe native "fifo" version 1 {depth = 2 : i64, element = !Flit, latency = 1 : i64, ready_policy = "local_occupancy"}
  gfir.module @links.Sink(%packet: !Flit, %west: !Ingress, %mixed: !Flit, %swapped: !Flit) -> (!Flit, !Ingress, !byte, !byte, !Flit)
      attributes {domains = ["default"], input_names = ["packet", "west", "mixed", "swapped"], output_names = ["direct", "queued", "stable", "late", "reversed"], source_owner = {package = "", path = "links.py"}} {
    %stable = ac.struct.get %mixed["tag"] : (!Flit) -> !byte
    %late = ac.struct.get %mixed["data"] : (!Flit) -> !byte
    gfir.yield %packet, %west, %stable, %late, %swapped : !Flit, !Ingress, !byte, !byte, !Flit
  }
  gfir.module @links.Top(%packet: !Flit, %send: !bit, %base: !byte, %other: !Flit) -> (!Flit, !Ingress, !byte, !byte, !Flit)
      attributes {domains = ["default"], input_names = ["packet", "send", "base", "other"], output_names = ["direct", "queued", "stable", "late", "reversed"], source_owner = {package = "", path = "links.py"}} {
    gfir.instance @slot of @Pipe
    gfir.instance @sink of @links.Sink
    %take = "ac.bits.constant"() <{value = #ac.math_int<1>}> : () -> !bit
    %ready = gfir.call @slot["raw_in"](%send, %packet) : (!bit, !Flit) -> !bit
    %valid, %head = gfir.call @slot["raw_out"](%take) : (!bit) -> (!bit, !Flit)
    %status:3 = gfir.call @slot["raw_status"]() : () -> (!bit, !bit, !Flit)
    %west = ac.struct.create(%status#1, %status#2) : (!bit, !Flit) -> !Ingress
    gfir.rule @offer(%go = %send : !bit, %x = %base : !byte) -> (!byte) {
      gfir.guard %go : !bit
      %one = "ac.bits.constant"() <{value = #ac.math_int<1>}> : () -> !byte
      %next = "ac.bits.binary"(%x, %one) <{opcode = "add"}> : (!byte, !byte) -> !byte
      gfir.yield %next : !byte
    }
    %offered = gfir.result @offer[0] : !byte
    %mixed = ac.struct.create(%base, %offered) : (!byte, !byte) -> !Flit
    %tag = ac.struct.get %other["tag"] : (!Flit) -> !byte
    %data = ac.struct.get %other["data"] : (!Flit) -> !byte
    %swapped = ac.struct.create(%data, %tag) : (!byte, !byte) -> !Flit
    %a, %b, %c, %d, %e = gfir.call @sink(%packet, %west, %mixed, %swapped) : (!Flit, !Ingress, !Flit, !Flit) -> (!Flit, !Ingress, !byte, !byte, !Flit)
    gfir.yield %a, %b, %c, %d, %e : !Flit, !Ingress, !byte, !byte, !Flit
  }
  gfir.root @links.Top kind "module" {domains = [{clock = {generated = "pyc_clk"}, edge = "rising", name = "default", reset = {generated = "pyc_rst"}}], execution_policy = {reset = "strict"}}
}
