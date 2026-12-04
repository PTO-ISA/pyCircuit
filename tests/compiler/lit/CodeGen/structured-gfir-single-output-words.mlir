// A scalar-only call can supply a single result. Packing it above a 31-bit
// field and a 32-bit field crosses the host word boundary at bit 63.
// RUN: %pycircuit_opt %s --gfir-verify -o %t.gfir
// RUN: %pycircuit_emit %t.gfir --input-stage gfir --target cpp > %t.behavior.json
// RUN: %pycircuit_opt %t.gfir --gfir-to-hwir --ac-verify-hardware -o %t.hwir
// RUN: %pycircuit_emit %t.hwir --target cpp > %t.final.json
// RUN: for mode in behavior final; do %python %inputs/unpack_bundle.py %t.$mode.json %t.$mode && %cxx -std=c++20 -pthread -I%include -I%t.$mode %inputs/structured-gfir-single-output-words.cpp @%t.$mode/sources.rsp -o %t.$mode.exe && %t.$mode.exe || exit; done

#loc = {path = "words.gfir", line = 1 : i64, column = 1 : i64, end_line = 1 : i64, end_column = 2 : i64}
#origin = {site = {definition = @Top, ast_path = []}, expansion = []}
#w31 = #ac.static_expr<{kind = "literal", location = #loc, origin = #origin, value = {kind = "integer", value = #ac.math_int<31>}}>
#w32 = #ac.static_expr<{kind = "literal", location = #loc, origin = #origin, value = {kind = "integer", value = #ac.math_int<32>}}>
#w95 = #ac.static_expr<{kind = "literal", location = #loc, origin = #origin, value = {kind = "integer", value = #ac.math_int<95>}}>
!b31 = !ac.bits<#w31>
!b32 = !ac.bits<#w32>
!b95 = !ac.bits<#w95>

module attributes {gfir.contract = 1 : i64} {
  gfir.module @Mix(%a: !b32, %b: !b32) -> (!b32)
      attributes {source_owner = {package = "", path = "words.py"}, input_names = ["a", "b"], output_names = ["mixed"]} {
    %key = "ac.bits.constant4"() {pattern = "10000001111001110101010000111001"} : () -> !b32
    %mask = "ac.bits.constant4"() {pattern = "00000000111111111111111111111111"} : () -> !b32
    %x = "ac.bits.binary"(%a, %key) {opcode = "xor"} : (!b32, !b32) -> !b32
    %y = "ac.bits.binary"(%x, %b) {opcode = "add"} : (!b32, !b32) -> !b32
    %z = "ac.bits.binary"(%y, %b) {opcode = "xor"} : (!b32, !b32) -> !b32
    %step = "ac.bits.binary"(%z, %key) {opcode = "add"} : (!b32, !b32) -> !b32
    %again = "ac.bits.binary"(%step, %key) {opcode = "xor"} : (!b32, !b32) -> !b32
    %diff = "ac.bits.binary"(%again, %b) {opcode = "xor"} : (!b32, !b32) -> !b32
    %masked = "ac.bits.binary"(%diff, %mask) {opcode = "and"} : (!b32, !b32) -> !b32
    %mixed = "ac.bits.binary"(%masked, %b) {opcode = "xor"} : (!b32, !b32) -> !b32
    %result = "ac.bits.unary"(%mixed) {opcode = "not"} : (!b32) -> !b32
    gfir.yield %result : !b32
  }
  gfir.module @Top(%a: !b32, %mid: !b31, %bottom: !b32) -> (!b95)
      attributes {source_owner = {package = "", path = "words.py"}, input_names = ["a", "mid", "bottom"], output_names = ["combined"]} {
    gfir.instance @mix of @Mix
    %high = gfir.call @mix(%a, %bottom) : (!b32, !b32) -> !b32
    %packed = "ac.bits.concat"(%high, %mid, %bottom) : (!b32, !b31, !b32) -> !b95
    gfir.yield %packed : !b95
  }
  gfir.root @Top kind "module" {domains = []}
}
