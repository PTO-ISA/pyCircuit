// The Rules edit different fields in the same row. Each Rule must see only
// its own proposals. Left also saves an intermediate version of the table,
// replaces another table with it, then overwrites exactly one row.
// RUN: %pycircuit_opt %s --gfir-verify -o %t.verified.mlir
// RUN: sed 's/%wide = .*$/%wide = "ac.bits.constant"() <{value = #ac.math_int<18446744073709551616>}> : () -> !ac.bits<80>/' %s > %t.oob.mlir
// RUN: not %pycircuit_emit %t.oob.mlir --input-stage gfir --target cpp > %t.bad 2> %t.err
// RUN: grep -q 'complete unsigned range is not proven' %t.err
// RUN: test ! -s %t.bad
// RUN: %pycircuit_emit %s --input-stage gfir --target cpp > %t.json
// RUN: %python %inputs/unpack_bundle.py %t.json %t.model
// RUN: grep -q 'static const auto pyc_rows' %t.model/sources/rows/Store.cpp
// RUN: RTLIB="$(dirname %pycircuit_emit)/../runtime/libpyc6_runtime.a"
// RUN: %cxx -std=c++20 -O2 -Wall -Wextra -Werror -isystem %include -I%t.model %inputs/structured-state-table.cpp @%t.model/sources.rsp "$RTLIB" -pthread -o %t.driver
// RUN: %t.driver

#two = #ac.static_expr<{kind = "literal", value = {kind = "integer", value = #ac.math_int<2>}}>
!bit = !ac.bits<1>
!byte = !ac.bits<8>
!Entry = !ac.struct<"rows.Entry">
!Rows = !ac.table<[#two], !Entry>

module attributes {ac.source_units = [{package = "", path = "rows.py"}], gfir.contract = 1 : i64, gfir.hierarchy = 1 : i64, gfir.profile = "pycircuit-v1"} {
  ac.struct "rows.Entry" fields [{name = "a", type = !byte}, {name = "b", type = !byte}]
  gfir.module @rows.Store(%at: !bit, %a: !byte, %b: !byte, %accept: !bit) -> (!Rows, !Rows, !Entry, !Entry)
      attributes {source_owner = {package = "", path = "rows.py"},
                  input_names = ["at", "a", "b", "accept"],
                  output_names = ["committed", "mirror", "left", "right"], domains = ["default"]} {
    %zero = "ac.bits.constant"() <{value = #ac.math_int<0>}> : () -> !byte
    %empty = ac.struct.create(%zero, %zero) : (!byte, !byte) -> !Entry
    %init = "ac.table.splat"(%empty) {shape = [#two]} : (!Entry) -> !Rows
    gfir.var @entries init %init : !Rows
    gfir.var @mirror init %init : !Rows
    gfir.rule @left(%i = %at : !bit, %x = %a : !byte, %allow = %accept : !bit) -> (!Entry) {
      gfir.write @entries[%i : !bit], %x {row_fields = ["a"]} : !byte
      %saved = gfir.read @entries : !Rows
      %one = "ac.bits.constant"() <{value = #ac.math_int<1>}> : () -> !byte
      %next = "ac.bits.binary"(%x, %one) <{opcode = "add"}> : (!byte, !byte) -> !byte
      gfir.write @entries[%i : !bit], %next {row_fields = ["a"]} : !byte
      %updated = gfir.read @entries : !Rows
      %row, %valid = "ac.table.get"(%updated, %i) : (!Rows, !bit) -> (!Entry, !bit)
      // A verified wide index is legal. The whole-table update supersedes it.
      %wide = "ac.bits.constant"() <{value = #ac.math_int<0>}> : () -> !ac.bits<80>
      gfir.write @mirror[%wide : !ac.bits<80>], %one {row_fields = ["a"]} : !byte
      gfir.write @mirror, %saved : !Rows
      %other = "ac.bits.unary"(%i) <{opcode = "not"}> : (!bit) -> !bit
      gfir.write @mirror[%other : !bit], %row : !Entry
      gfir.guard %allow : !bit
      gfir.yield %row : !Entry
    }
    gfir.rule @right(%i = %at : !bit, %y = %b : !byte) -> (!Entry) {
      gfir.write @entries[%i : !bit], %y {row_fields = ["b"]} : !byte
      %updated = gfir.read @entries : !Rows
      %row, %valid = "ac.table.get"(%updated, %i) : (!Rows, !bit) -> (!Entry, !bit)
      gfir.yield %row : !Entry
    }
    %table = gfir.read @entries : !Rows
    %copy = gfir.read @mirror : !Rows
    %previewA = gfir.result @left[0] : !Entry
    %previewB = gfir.result @right[0] : !Entry
    gfir.yield %table, %copy, %previewA, %previewB : !Rows, !Rows, !Entry, !Entry
  }
  gfir.root @rows.Store kind "module" {domains = [{clock = {generated = "pyc_clk"}, edge = "rising", name = "default", reset = {generated = "pyc_rst"}}], execution_policy = {reset = "strict"}}
}
