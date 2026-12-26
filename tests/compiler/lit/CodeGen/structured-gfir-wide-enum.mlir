// The input has nominally distinct enums with the same width. A gap in the
// member codes is an ordinary known value. X/Z constants remain unsupported.
// RUN: %pycircuit_emit %s --input-stage gfir --target cpp > %t.json
// RUN: %python %inputs/unpack_bundle.py %t.json %t.dir
// RUN: %cxx -std=c++20 -pthread -I%include -I%t.dir %inputs/structured-gfir-wide-enum.cpp @%t.dir/sources.rsp -o %t.exe
// RUN: %t.exe
// RUN: sed 's/pattern = "10"/pattern = "1x"/' %s > %t.unknown.mlir
// RUN: not %pycircuit_emit %t.unknown.mlir --input-stage gfir --target cpp 2>&1 | %FileCheck %s
// CHECK: expected a two-state integer constant without X/Z

!u1 = !ac.bits<1>
!u2 = !ac.bits<2>
!u64 = !ac.bits<64>
!u80 = !ac.bits<80>
!mode = !ac.enum<"wide.model.Mode">
!kind = !ac.enum<"wide.model.Kind">

module attributes {ac.source_units = [{package = "wide", path = "model.py"}], gfir.contract = 1 : i64, gfir.hierarchy = 1 : i64, gfir.profile = "pycircuit-v1"} {
  "ac.enum"() {sym_name = "wide.model.Mode", width = #ac.math_int<2>, encoding = "explicit", members = [{name = "IDLE", code = #ac.math_int<0>}, {name = "WAIT", code = #ac.math_int<2>}]} : () -> ()
  "ac.enum"() {sym_name = "wide.model.Kind", width = #ac.math_int<2>, encoding = "explicit", members = [{name = "WAIT", code = #ac.math_int<1>}]} : () -> ()
  gfir.module @wide.model.Wide(%word: !u80, %code: !u2, %source: !u64) -> (!u80, !u80, !mode, !u1, !u2, !mode, !kind, !u2)
      attributes {source_owner = {package = "wide", path = "model.py"}, input_names = ["word", "code", "source"], output_names = ["previous", "extended", "mode", "valid", "raw", "wait_mode", "wait_kind", "pattern"], domains = ["default"]} {
    %init = "ac.bits.constant"() {value = #ac.math_int<604462909807314587353097>} : () -> !u80
    gfir.var @saved init %init : !u80
    %old = gfir.read @saved : !u80
    %extended = "ac.bits.resize"(%source) {mode = "sext"} : (!u64) -> !u80
    %mode, %valid = "ac.enum.from_bits"(%code) : (!u2) -> (!mode, !u1)
    %raw = "ac.enum.to_bits"(%mode) : (!mode) -> !u2
    %wait = "ac.enum.create"() {member = "WAIT"} : () -> !mode
    %other = "ac.enum.create"() {member = "WAIT"} : () -> !kind
    %pattern = "ac.bits.constant4"() {pattern = "10"} : () -> !u2
    gfir.rule @advance(%v = %word : !u80) -> () {
      gfir.write @saved, %v : !u80
      gfir.yield
    }
    gfir.yield %old, %extended, %mode, %valid, %raw, %wait, %other, %pattern : !u80, !u80, !mode, !u1, !u2, !mode, !kind, !u2
  }
  gfir.root @wide.model.Wide kind "module" {domains = [{name = "default", edge = "rising", clock = {generated = "pyc_clk"}, reset = {generated = "pyc_rst"}}]}
}
