// One physical row feeds a Rule and a later output. Another read needs only
// the second field; its out-of-range arm must leave the fallback usable.
// RUN: %pycircuit_opt %s --gfir-verify -o %t.verified.mlir
// RUN: %pycircuit_emit %s --input-stage gfir --target cpp > %t.json
// RUN: %python %inputs/unpack_bundle.py %t.json %t.model
// RUN: RTLIB="$(dirname %pycircuit_emit)/../runtime/libpyc6_runtime.a"
// RUN: %cxx -std=c++20 -O2 -Wall -Wextra -Werror -isystem %include -I%t.model %inputs/structured-static-row.cpp @%t.model/sources.rsp "$RTLIB" -pthread -o %t.driver
// RUN: %t.driver

#two = #ac.static_expr<{kind = "literal", value = {kind = "integer", value = #ac.math_int<2>}}>
!bit = !ac.bits<1>
!byte = !ac.bits<8>
!Entry = !ac.struct<"rows.Entry">
!Box = !ac.struct<"rows.Box">
!Rows = !ac.table<[#two], !Entry>

module attributes {ac.source_units = [{package = "", path = "rows.py"}], gfir.contract = 1 : i64, gfir.hierarchy = 1 : i64, gfir.profile = "pycircuit-v1"} {
  ac.struct "rows.Entry" fields [{name = "a", type = !byte}, {name = "b", type = !byte}]
  ac.struct "rows.Box" fields [{name = "value", type = !byte}]
  gfir.module @rows.Reader(%table: !Rows, %i: !ac.bits<2>) -> (!Box, !byte, !byte)
      attributes {domains = ["default"], input_names = ["table", "i"], output_names = ["first", "second", "safe"], source_owner = {package = "", path = "rows.py"}} {
    %zero = "ac.bits.constant"() <{value = #ac.math_int<0>}> : () -> !bit
    %row, %ok = "ac.table.get"(%table, %zero) : (!Rows, !bit) -> (!Entry, !bit)
    %a = ac.struct.get %row["a"] : (!Entry) -> !byte
    %b = ac.struct.get %row["b"] : (!Entry) -> !byte
    gfir.rule @capture(%x = %a : !byte) -> (!byte) {
      gfir.yield %x : !byte
    }
    %published = gfir.result @capture[0] : !byte
    %boxed = ac.struct.create(%published) : (!byte) -> !Box
    %other, %valid = "ac.table.get"(%table, %i) : (!Rows, !ac.bits<2>) -> (!Entry, !bit)
    %field = ac.struct.get %other["b"] : (!Entry) -> !byte
    %chosen = "ac.bits.select"(%valid, %field, %a) : (!bit, !byte, !byte) -> !byte
    gfir.yield %boxed, %b, %chosen : !Box, !byte, !byte
  }
  gfir.module @rows.Top(%a: !byte, %b: !byte, %i: !ac.bits<2>) -> (!Box, !byte, !byte)
      attributes {domains = ["default"], input_names = ["a", "b", "i"], output_names = ["first", "second", "safe"], source_owner = {package = "", path = "rows.py"}} {
    gfir.instance @reader of @rows.Reader
    %entry = ac.struct.create(%a, %b) : (!byte, !byte) -> !Entry
    %rows = "ac.table.splat"(%entry) {shape = [#two]} : (!Entry) -> !Rows
    %x, %y, %z = gfir.call @reader(%rows, %i) : (!Rows, !ac.bits<2>) -> (!Box, !byte, !byte)
    gfir.yield %x, %y, %z : !Box, !byte, !byte
  }
  gfir.root @rows.Top kind "module" {domains = [{clock = {generated = "pyc_clk"}, edge = "rising", name = "default", reset = {generated = "pyc_rst"}}], execution_policy = {reset = "strict"}}
}
