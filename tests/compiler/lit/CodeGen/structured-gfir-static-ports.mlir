// No Rule drives this design. Scheduling entire instances would invent
// a cycle, but individual outputs form the chain a.x -> b.x -> a.y -> b.y.
// RUN: %pycircuit_opt %s --gfir-verify -o %t.verified.mlir
// RUN: %pycircuit_emit %s --input-stage gfir --target cpp > %t.json
// RUN: not grep -qE 'pyc_model::Wire<|std::function<[^;(]+\(\)>' %t.json
// RUN: %python %inputs/unpack_bundle.py %t.json %t.model
// RUN: RTLIB="$(dirname %pycircuit_emit)/../runtime/libpyc6_runtime.a"
// RUN: %cxx -std=c++20 -O2 -Wall -Wextra -Werror -isystem %include -I%t.model %inputs/structured-static-ports.cpp @%t.model/sources.rsp "$RTLIB" -pthread -o %t.driver
// RUN: %t.driver

!byte = !ac.bits<8>
module attributes {ac.source_units = [{package = "", path = "lanes.py"}], gfir.contract = 1 : i64, gfir.hierarchy = 1 : i64, gfir.profile = "pycircuit-v1"} {
  gfir.module @lanes.Inc(%u: !byte, %v: !byte) -> (!byte, !byte)
      attributes {domains = ["default"], input_names = ["u", "v"], output_names = ["x", "y"], source_owner = {package = "", path = "lanes.py"}} {
    %one = "ac.bits.constant"() <{value = #ac.math_int<1>}> : () -> !byte
    %x = "ac.bits.binary"(%u, %one) <{opcode = "add"}> : (!byte, !byte) -> !byte
    %y = "ac.bits.binary"(%v, %one) <{opcode = "add"}> : (!byte, !byte) -> !byte
    gfir.yield %x, %y : !byte, !byte
  }
  gfir.module @lanes.Dut(%data: !byte) -> (!byte)
      attributes {domains = ["default"], input_names = ["data"], output_names = ["total"], source_owner = {package = "", path = "lanes.py"}} {
    gfir.instance @a of @lanes.Inc
    gfir.instance @b of @lanes.Inc
    %ax, %ay = gfir.call @a(%data, %bx) : (!byte, !byte) -> (!byte, !byte)
    %bx, %by = gfir.call @b(%ax, %ay) : (!byte, !byte) -> (!byte, !byte)
    gfir.yield %by : !byte
  }
  gfir.root @lanes.Dut kind "module" {domains = [{clock = {generated = "pyc_clk"}, edge = "rising", name = "default", reset = {generated = "pyc_rst"}}], execution_policy = {reset = "strict"}}
}
