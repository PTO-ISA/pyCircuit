// A Module exposes its pre-commit state and Rule results to an external driver.
// Only a committed cycle or a synchronous reset advances the model.
// RUN: %pycircuit_opt %s --gfir-verify -o %t.verified.mlir
// RUN: %pycircuit_emit %s --input-stage gfir --target cpp > %t.json
// RUN: %python %inputs/unpack_bundle.py %t.json %t.model
// RUN: RTLIB="$(dirname %pycircuit_emit)/../runtime/libpyc6_runtime.a"
// RUN: %cxx -std=c++20 -O2 -Wall -Wextra -Werror -isystem %include -I%t.model %inputs/structured-module-ports.cpp @%t.model/sources.rsp "$RTLIB" -pthread -o %t.driver
// RUN: %t.driver

module attributes {ac.source_units = [{package = "", path = "ports.py"}], gfir.contract = 1 : i64, gfir.hierarchy = 1 : i64, gfir.profile = "pycircuit-v1"} {
  gfir.module @ports.EnabledRegister(%data: !ac.bits<8>, %enable: !ac.bits<1>) -> (!ac.bits<8>, !ac.bits<8>)
      attributes {domains = ["default"], input_names = ["data", "enable"], output_names = ["committed", "sampled"], source_owner = {package = "", path = "ports.py"}} {
    %zero = "ac.bits.constant"() <{value = #ac.math_int<0>}> : () -> !ac.bits<8>
    gfir.var @saved init %zero : !ac.bits<8>
    gfir.rule @record(%d = %data : !ac.bits<8>, %en = %enable : !ac.bits<1>) -> (!ac.bits<8>) {
      // Natural completion is true even for zero iterations. An explicit
      // break on the last iteration still makes completion false.
      %init:2 = gfir.loop range 0 init(%d) : (!ac.bits<8>) -> (!ac.bits<8>, !ac.bits<1>) {
      ^bb0(%z: i64, %v: !ac.bits<8>):
        gfir.step(%v) : (!ac.bits<8>)
      }
      gfir.guard %init#1 : !ac.bits<1>
      %done:2 = gfir.loop range 1 init(%init#0) : (!ac.bits<8>) -> (!ac.bits<8>, !ac.bits<1>) {
      ^bb0(%i: i64, %x: !ac.bits<8>):
        %stop = "ac.bits.unary"(%en) {opcode = "not"} : (!ac.bits<1>) -> !ac.bits<1>
        gfir.step(%x) : (!ac.bits<8>) break_if %stop : !ac.bits<1>
      }
      gfir.guard %done#1 : !ac.bits<1>
      gfir.write @saved, %d : !ac.bits<8>
      gfir.yield %d : !ac.bits<8>
    }
    %old = gfir.read @saved : !ac.bits<8>
    %sampled = gfir.result @record[0] : !ac.bits<8>
    gfir.yield %old, %sampled : !ac.bits<8>, !ac.bits<8>
  }
  gfir.root @ports.EnabledRegister kind "module" {domains = [{clock = {generated = "pyc_clk"}, edge = "rising", name = "default", reset = {generated = "pyc_rst"}}], execution_policy = {reset = "strict"}}
}
