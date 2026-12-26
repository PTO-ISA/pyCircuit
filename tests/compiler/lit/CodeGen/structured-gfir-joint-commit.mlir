// An output queue can still reject a transaction after its input pop,
// child Method, row write and local counter have all made proposals.
// RUN: %pycircuit_opt %s --gfir-verify -o %t.verified.mlir
// RUN: %pycircuit_emit %s --input-stage gfir --target cpp > %t.json
// RUN: %python %inputs/unpack_bundle.py %t.json %t.model
// RUN: RTLIB="$(dirname %pycircuit_emit)/../runtime/libpyc6_runtime.a"
// RUN: %cxx -std=c++20 -O2 -Wall -Wextra -Werror -isystem %include -I%t.model %inputs/structured-joint-commit.cpp @%t.model/sources.rsp "$RTLIB" -pthread -o %t.driver
// RUN: %t.driver

#two = #ac.static_expr<{kind = "literal", value = {kind = "integer", value = #ac.math_int<2>}}>
!bit = !ac.bits<1>
!byte = !ac.bits<8>
!Rows = !ac.table<[#two], !byte>

module attributes {ac.source_units = [{package = "", path = "joint.py"}], gfir.contract = 1 : i64, gfir.hierarchy = 1 : i64, gfir.profile = "pycircuit-v1"} {
  gfir.primitive @Slot native "fifo" version 1 {depth = 1 : i64, element = !byte, latency = 1 : i64, ready_policy = "local_occupancy"}
  gfir.module @joint.Adder() -> () attributes {source_owner = {package = "", path = "joint.py"}, input_names = [], output_names = [], domains = ["default"]} {
    %zero = "ac.bits.constant"() <{value = #ac.math_int<0>}> : () -> !byte
    gfir.var @total init %zero : !byte
    gfir.method @add(%x: !byte) -> (!byte) {
      %old = gfir.read @total : !byte
      %sum = "ac.bits.binary"(%old, %x) <{opcode = "add"}> : (!byte, !byte) -> !byte
      gfir.write @total, %sum : !byte
      gfir.yield %sum : !byte
    }
    gfir.yield
  }
  gfir.module @joint.Pipe(%send: !bit, %payload: !byte, %take: !bit) -> (!byte)
      attributes {source_owner = {package = "", path = "joint.py"}, input_names = ["send", "payload", "take"], output_names = ["proposal"], domains = ["default"]} {
    %zero = "ac.bits.constant"() <{value = #ac.math_int<0>}> : () -> !byte
    %init = "ac.table.splat"(%zero) {shape = [#two]} : (!byte) -> !Rows
    gfir.var @entries init %init : !Rows
    gfir.var @count init %zero : !byte
    gfir.var @ticks init %zero : !byte
    gfir.instance @adder of @joint.Adder
    gfir.call @adder() : () -> ()
    gfir.instance @ingress of @Slot
    gfir.instance @egress of @Slot
    gfir.rule @feed(%go = %send : !bit, %data = %payload : !byte) -> () {
      gfir.guard %go : !bit
      gfir.call @ingress["in"](%data) : (!byte) -> ()
      gfir.yield
    }
    gfir.rule @transfer() -> (!byte) {
      %head = gfir.call @ingress["out"]() : () -> !byte
      %sum = gfir.call @adder["add"](%head) : (!byte) -> !byte
      %at = "ac.bits.constant"() <{value = #ac.math_int<1>}> : () -> !bit
      gfir.write @entries[%at : !bit], %sum : !byte
      %old = gfir.read @count : !byte
      %one = "ac.bits.constant"() <{value = #ac.math_int<1>}> : () -> !byte
      %inc = "ac.bits.binary"(%old, %one) <{opcode = "add"}> : (!byte, !byte) -> !byte
      gfir.write @count, %inc : !byte
      gfir.call @egress["in"](%sum) : (!byte) -> ()
      gfir.yield %sum : !byte
    }
    gfir.rule @drain(%go = %take : !bit) -> () {
      gfir.guard %go : !bit
      %value = gfir.call @egress["out"]() : () -> !byte
      gfir.yield
    }
    gfir.rule @independent() -> () {
      %old = gfir.read @ticks : !byte
      %one = "ac.bits.constant"() <{value = #ac.math_int<1>}> : () -> !byte
      %inc = "ac.bits.binary"(%old, %one) <{opcode = "add"}> : (!byte, !byte) -> !byte
      gfir.write @ticks, %inc : !byte
      gfir.yield
    }
    %candidate = gfir.result @transfer[0] : !byte
    gfir.yield %candidate : !byte
  }
  gfir.root @joint.Pipe kind "module" {domains = [{clock = {generated = "pyc_clk"}, edge = "rising", name = "default", reset = {generated = "pyc_rst"}}], execution_policy = {reset = "strict"}}
}
