// The child may publish no result. Computing x+1 for the true arm must
// neither disable the false arm nor reuse last cycle's published value.
// RUN: %pycircuit_opt %s --gfir-verify -o %t.verified.mlir
// RUN: %pycircuit_emit %s --input-stage gfir --target cpp > %t.json
// RUN: %python %inputs/unpack_bundle.py %t.json %t.model
// RUN: RTLIB="$(dirname %pycircuit_emit)/../runtime/libpyc6_runtime.a"
// RUN: %cxx -std=c++20 -O2 -Wall -Wextra -Werror -isystem %include -I%t.model %inputs/structured-static-select.cpp @%t.model/sources.rsp "$RTLIB" -pthread -o %t.driver
// RUN: %t.driver

!bit = !ac.bits<1>
!byte = !ac.bits<8>
module attributes {ac.source_units = [{package = "", path = "offers.py"}], gfir.contract = 1 : i64, gfir.hierarchy = 1 : i64, gfir.profile = "pycircuit-v1"} {
  gfir.module @offers.Provider(%enable: !bit, %data: !byte) -> (!byte)
      attributes {domains = ["default"], input_names = ["enable", "data"], output_names = ["offered"], source_owner = {package = "", path = "offers.py"}} {
    gfir.rule @serve(%go = %enable : !bit, %d = %data : !byte) -> (!byte) {
      gfir.guard %go : !bit
      gfir.yield %d : !byte
    }
    %out = gfir.result @serve[0] : !byte
    gfir.yield %out : !byte
  }
  gfir.module @offers.Dut(%enable: !bit, %choose: !bit, %data: !byte) -> (!byte, !byte)
      attributes {domains = ["default"], input_names = ["enable", "choose", "data"], output_names = ["seen", "chosen"], source_owner = {package = "", path = "offers.py"}} {
    %zero = "ac.bits.constant"() <{value = #ac.math_int<0>}> : () -> !byte
    gfir.var @seen init %zero : !byte
    gfir.instance @source of @offers.Provider
    gfir.rule @consume(%x = %out : !byte, %sel = %choose : !bit) -> (!byte) {
      %one = "ac.bits.constant"() <{value = #ac.math_int<1>}> : () -> !byte
      %plus = "ac.bits.binary"(%x, %one) <{opcode = "add"}> : (!byte, !byte) -> !byte
      %value = "ac.bits.select"(%sel, %plus, %one) : (!bit, !byte, !byte) -> !byte
      gfir.write @seen, %value : !byte
      gfir.yield %value : !byte
    }
    %out = gfir.call @source(%enable, %data) : (!bit, !byte) -> !byte
    %old = gfir.read @seen : !byte
    %chosen = gfir.result @consume[0] : !byte
    gfir.yield %old, %chosen : !byte, !byte
  }
  gfir.root @offers.Dut kind "module" {domains = [{clock = {generated = "pyc_clk"}, edge = "rising", name = "default", reset = {generated = "pyc_rst"}}], execution_policy = {reset = "strict"}}
}
