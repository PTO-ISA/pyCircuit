// RUN: %pycircuit_emit %s --input-stage gfir --target cpp --cpp-entry known-pure > %t.json
// RUN: %python %inputs/unpack_bundle.py %t.json %t.gen
// RUN: RTLIB="$(dirname %pycircuit_emit)/../runtime/libpyc6_runtime.a"; if test ! -f "$RTLIB"; then RTLIB="$(dirname %pycircuit_emit)/../lib/libpyc6_runtime.a"; fi; %cxx -std=c++20 -O2 -pthread -I%include -I%t.gen %inputs/structured-gfir-known-pure.cpp @%t.gen/sources.rsp "$RTLIB" -o %t.exe
// RUN: %t.exe

#origin = {site = {definition = @Lookup, ast_path = []}, expansion = []}
#loc = {path = "lookup.py", line = 1 : i64, column = 1 : i64, end_line = 1 : i64, end_column = 2 : i64}
#w1 = #ac.static_expr<{kind = "literal", value = {kind = "integer", value = #ac.math_int<1>}, origin = #origin, location = #loc}>
#w2 = #ac.static_expr<{kind = "literal", value = {kind = "integer", value = #ac.math_int<2>}, origin = #origin, location = #loc}>
#w3 = #ac.static_expr<{kind = "literal", value = {kind = "integer", value = #ac.math_int<3>}, origin = #origin, location = #loc}>
#w8 = #ac.static_expr<{kind = "literal", value = {kind = "integer", value = #ac.math_int<8>}, origin = #origin, location = #loc}>
#w32 = #ac.static_expr<{kind = "literal", value = {kind = "integer", value = #ac.math_int<32>}, origin = #origin, location = #loc}>
#w33 = #ac.static_expr<{kind = "literal", value = {kind = "integer", value = #ac.math_int<33>}, origin = #origin, location = #loc}>
!Index = !ac.bits<#w2>
!Byte = !ac.bits<#w8>
!Bit = !ac.bits<#w1>
!Rows = !ac.table<[#w3], !Byte>
!Word = !ac.bits<#w32>
!Packed = !ac.bits<#w33>

module attributes {gfir.contract = 1 : i64} {
  gfir.module @Lookup(%rows: !Rows, %index: !Index, %payload: !Word) -> (!Byte, !Bit, !Packed)
      attributes {source_owner = {package = "", path = "lookup.py"},
                  input_names = ["rows", "index", "payload"], output_names = ["selected", "in_range", "flagged_payload"]} {
    %value, %range = "ac.table.get"(%rows, %index) : (!Rows, !Index) -> (!Byte, !Bit)
    %packed = "ac.bits.concat"(%range, %payload) : (!Bit, !Word) -> !Packed
    gfir.yield %value, %range, %packed : !Byte, !Bit, !Packed
  }
  gfir.root @Lookup kind "module"
}
