// RUN: %pycircuit_emit %s --input-stage gfir --target cpp --cpp-entry known-pure > %t.json
// RUN: %python %inputs/unpack_bundle.py %t.json %t.gen
// RUN: RTLIB="$(dirname %pycircuit_emit)/../runtime/libpyc6_runtime.a"; if test ! -f "$RTLIB"; then RTLIB="$(dirname %pycircuit_emit)/../lib/libpyc6_runtime.a"; fi; %cxx -std=c++20 -pthread -I%include -I%t.gen %inputs/structured-gfir-known-pure.cpp @%t.gen/sources.rsp "$RTLIB" -o %t.exe
// RUN: %t.exe

#origin = {site = {definition = @Lookup, ast_path = []}, expansion = []}
#loc = {path = "lookup.py", line = 1 : i64, column = 1 : i64, end_line = 1 : i64, end_column = 2 : i64}
#w1 = #ac.static_expr<{kind = "literal", value = {kind = "integer", value = #ac.math_int<1>}, origin = #origin, location = #loc}>
#w2 = #ac.static_expr<{kind = "literal", value = {kind = "integer", value = #ac.math_int<2>}, origin = #origin, location = #loc}>
#w3 = #ac.static_expr<{kind = "literal", value = {kind = "integer", value = #ac.math_int<3>}, origin = #origin, location = #loc}>
#w8 = #ac.static_expr<{kind = "literal", value = {kind = "integer", value = #ac.math_int<8>}, origin = #origin, location = #loc}>
!Index = !ac.bits<#w2>
!Byte = !ac.bits<#w8>
!Bit = !ac.bits<#w1>
!Rows = !ac.table<[#w3], !Byte>

module attributes {gfir.contract = 1 : i64} {
  gfir.module @Lookup(%rows: !Rows, %index: !Index) -> (!Byte, !Bit)
      attributes {source_owner = {package = "", path = "lookup.py"},
                  input_names = ["rows", "index"], output_names = ["selected", "in_range"]} {
    %value, %range = "ac.table.get"(%rows, %index) : (!Rows, !Index) -> (!Byte, !Bit)
    gfir.yield %value, %range : !Byte, !Bit
  }
  gfir.root @Lookup kind "module"
}
