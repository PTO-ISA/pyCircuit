// Only the sink Rule observes the parent's response. The source Rule can
// run first, even when a disabled source leaves the whole response absent.
// RUN: %pycircuit_opt %s --gfir-verify -o %t.verified.mlir
// RUN: %pycircuit_emit %s --input-stage gfir --target cpp --format schedule | %FileCheck %s
// RUN: %pycircuit_emit %s --input-stage gfir --target cpp > %t.json
// RUN: %python %inputs/unpack_bundle.py %t.json %t.model
// RUN: RTLIB="$(dirname %pycircuit_emit)/../runtime/libpyc6_runtime.a"
// RUN: %cxx -std=c++20 -Wall -Wextra -Werror -isystem %include -I%t.model %inputs/structured-rule-feedback.cpp @%t.model/sources.rsp "$RTLIB" -pthread -o %t.driver
// RUN: %t.driver
// CHECK: order root.cell.produce root.respond root.cell.consume

// Reading the response in the source Rule itself creates a real cycle.
// RUN: sed 's/%%data = %%seed/%%data = %%reply/' %s > %t.cycle.mlir
// RUN: not %pycircuit_opt %t.cycle.mlir --gfir-verify -o /dev/null 2>&1 | %FileCheck %s --check-prefix=CYCLE
// CYCLE: error: {{.*}}cycle

// Capturing the response from the Method invoked by respond closes a cycle.
// RUN: sed 's/%%data = %%request/%%data = %%reply/' %s > %t.method-cycle.mlir
// RUN: not %pycircuit_opt %t.method-cycle.mlir --gfir-verify -o /dev/null 2>&1 | %FileCheck %s --check-prefix=CYCLE

// An unused inverter must still pass the combinational cycle check.
// RUN: sed '/^    %%unused =/s/%%seed/%%unused/' %s > %t.unused-cycle.mlir
// RUN: not %pycircuit_opt %t.unused-cycle.mlir --gfir-verify -o /dev/null 2>&1 | %FileCheck %s --check-prefix=CYCLE

!byte = !ac.bits<8>
!bit = !ac.bits<1>
module attributes {ac.source_units = [{package = "", path = "feedback.py"}], gfir.contract = 1 : i64, gfir.hierarchy = 1 : i64, gfir.profile = "pycircuit-v1"} {
  gfir.module @feedback.Cell(%seed: !byte, %enable: !bit, %reply: !byte) -> (!byte, !byte)
      attributes {domains = ["default"], input_names = ["seed", "enable", "reply"], output_names = ["request", "stored"], source_owner = {package = "", path = "feedback.py"}} {
    %zero = "ac.bits.constant"() <{value = #ac.math_int<0>}> : () -> !byte
    gfir.var @saved init %zero : !byte
    gfir.rule @produce(%data = %seed : !byte, %go = %enable : !bit) -> (!byte) {
      gfir.guard %go : !bit
      gfir.yield %data : !byte
    }
    %request = gfir.result @produce[0] : !byte
    gfir.rule @consume(%value = %reply : !byte) -> () {
      gfir.write @saved, %value : !byte
      gfir.yield
    }
    %old = gfir.read @saved : !byte
    gfir.yield %request, %old : !byte, !byte
  }
  gfir.module @feedback.Top(%seed: !byte, %enable: !bit) -> (!byte, !byte)
      attributes {domains = ["default"], input_names = ["seed", "enable"], output_names = ["reply", "stored"], source_owner = {package = "", path = "feedback.py"}} {
    gfir.instance @cell of @feedback.Cell
    %unused = "ac.bits.unary"(%seed) <{opcode = "not"}> : (!byte) -> !byte
    %request, %stored = gfir.call @cell(%seed, %enable, %reply) : (!byte, !bit, !byte) -> (!byte, !byte)
    gfir.method @sample()[%data = %request : !byte] -> (!byte) {
      gfir.yield %data : !byte
    }
    gfir.rule @respond() -> (!byte) {
      %value = gfir.call self["sample"]() : () -> !byte
      %one = "ac.bits.constant"() <{value = #ac.math_int<1>}> : () -> !byte
      %next = "ac.bits.binary"(%value, %one) <{opcode = "add"}> : (!byte, !byte) -> !byte
      gfir.yield %next : !byte
    }
    %reply = gfir.result @respond[0] : !byte
    gfir.yield %reply, %stored : !byte, !byte
  }
  gfir.root @feedback.Top kind "module" {domains = [{clock = {generated = "pyc_clk"}, edge = "rising", name = "default", reset = {generated = "pyc_rst"}}], execution_policy = {reset = "strict"}}
}
