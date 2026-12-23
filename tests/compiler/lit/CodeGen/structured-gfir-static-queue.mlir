// Reading valid must not freeze ready before take has resolved. Likewise
// payload.copy depends only on payload.source, not on the entire aggregate.
// RUN: %pycircuit_opt %s --gfir-verify -o %t.verified.mlir
// RUN: %pycircuit_emit %s --input-stage gfir --target cpp > %t.json
// RUN: %python %inputs/unpack_bundle.py %t.json %t.model
// RUN: RTLIB="$(dirname %pycircuit_emit)/../runtime/libpyc6_runtime.a"
// RUN: %cxx -std=c++20 -O2 -Wall -Wextra -Werror -isystem %include -I%t.model %inputs/structured-static-queue.cpp @%t.model/sources.rsp "$RTLIB" -pthread -o %t.driver
// RUN: %t.driver

!bit = !ac.bits<1>
!byte = !ac.bits<8>
!Status = !ac.struct<"Status">
!Payload = !ac.struct<"Payload">
module attributes {ac.source_units = [{package = "", path = "mailbox.py"}], gfir.contract = 1 : i64, gfir.hierarchy = 1 : i64, gfir.profile = "pycircuit-v1"} {
  ac.struct "Status" fields [{name = "valid", type = !bit}, {name = "ready", type = !bit}]
  ac.struct "Payload" fields [{name = "copy", type = !byte}, {name = "source", type = !byte}]
  gfir.primitive @Slot native "fifo" version 1 {depth = 1 : i64, element = !byte, latency = 1 : i64, ready_policy = "downstream_pop"}
  gfir.module @mailbox.Dut(%data: !byte, %drain: !bit) -> (!byte, !byte)
      attributes {domains = ["default"], input_names = ["data", "drain"], output_names = ["taken", "sent"], source_owner = {package = "", path = "mailbox.py"}} {
    gfir.instance @q of @Slot
    %s:3 = gfir.call @q["raw_status"]() : () -> (!bit, !bit, !byte)
    %status = ac.struct.create(%s#1, %s#0) : (!bit, !bit) -> !Status
    %ready = ac.struct.get %status["ready"] : (!Status) -> !bit
    %feedback = ac.struct.get %payload["source"] : (!Payload) -> !byte
    %payload = ac.struct.create(%feedback, %data) : (!byte, !byte) -> !Payload
    %copy = ac.struct.get %payload["copy"] : (!Payload) -> !byte
    gfir.rule @take(%pack = %status : !Status, %go = %drain : !bit) -> (!byte) {
      %v = ac.struct.get %pack["valid"] : (!Status) -> !bit
      %en = "ac.bits.binary"(%v, %go) <{opcode = "and"}> : (!bit, !bit) -> !bit
      gfir.guard %en : !bit
      %old = gfir.call @q["out"]() : () -> !byte
      gfir.yield %old : !byte
    }
    gfir.rule @send(%r = %ready : !bit, %x = %copy : !byte) -> (!byte) {
      gfir.guard %r : !bit
      gfir.call @q["in"](%x) : (!byte) -> ()
      gfir.yield %x : !byte
    }
    %taken = gfir.result @take[0] : !byte
    %sent = gfir.result @send[0] : !byte
    gfir.yield %taken, %sent : !byte, !byte
  }
  gfir.root @mailbox.Dut kind "module" {domains = [{clock = {generated = "pyc_clk"}, edge = "rising", name = "default", reset = {generated = "pyc_rst"}}], execution_policy = {reset = "strict"}}
}
