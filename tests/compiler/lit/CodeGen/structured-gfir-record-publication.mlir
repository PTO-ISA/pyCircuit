// Run the same update with either the whole committed record or just its rows
// on the first output. Both interfaces also publish the indexed write's sibling.
// RUN: %pycircuit_opt %s --gfir-verify -o %t.whole.gfir
// RUN: sed -e 's/!Record, !Pair/!Rows, !Pair/g' -e 's/"old", "preview"/"rows", "preview"/' -e 's/%%old, %%preview/%%committed_rows, %%preview/' %s > %t.field-input.mlir
// RUN: %pycircuit_opt %t.field-input.mlir --gfir-verify -o %t.fields.gfir
// RUN: for mode in whole fields; do %pycircuit_opt %t.$mode.gfir --gfir-to-hwir --ac-verify-hardware -o %t.$mode.hwir || exit; %pycircuit_emit %t.$mode.hwir --target cpp > %t.$mode.json || exit; %python %inputs/unpack_bundle.py %t.$mode.json %t.$mode.cpp || exit; done
// RUN: RTLIB="$(dirname %pycircuit_emit)/../runtime/libpyc6_runtime.a"; if test ! -f "$RTLIB"; then RTLIB="$(dirname %pycircuit_emit)/../lib/libpyc6_runtime.a"; fi; for mode in whole fields; do %cxx -std=c++20 -pthread -I%include -I%t.$mode.cpp %inputs/structured-gfir-record-publication.cpp @%t.$mode.cpp/sources.rsp "$RTLIB" -o %t.$mode.exe || exit; %t.$mode.exe || exit; done

#w1 = #ac.static_expr<{kind = "literal", value = {kind = "integer", value = #ac.math_int<1>}, origin = {site = {definition = @Top, ast_path = []}, expansion = []}, location = {path = "record.py", line = 1 : i64, column = 1 : i64, end_line = 1 : i64, end_column = 2 : i64}}>
#w2 = #ac.static_expr<{kind = "literal", value = {kind = "integer", value = #ac.math_int<2>}, origin = {site = {definition = @Top, ast_path = []}, expansion = []}, location = {path = "record.py", line = 1 : i64, column = 1 : i64, end_line = 1 : i64, end_column = 2 : i64}}>
#w8 = #ac.static_expr<{kind = "literal", value = {kind = "integer", value = #ac.math_int<8>}, origin = {site = {definition = @Top, ast_path = []}, expansion = []}, location = {path = "record.py", line = 1 : i64, column = 1 : i64, end_line = 1 : i64, end_column = 2 : i64}}>
#w44 = #ac.static_expr<{kind = "literal", value = {kind = "integer", value = #ac.math_int<44>}, origin = {site = {definition = @Top, ast_path = []}, expansion = []}, location = {path = "record.py", line = 1 : i64, column = 1 : i64, end_line = 1 : i64, end_column = 2 : i64}}>
#w64 = #ac.static_expr<{kind = "literal", value = {kind = "integer", value = #ac.math_int<64>}, origin = {site = {definition = @Top, ast_path = []}, expansion = []}, location = {path = "record.py", line = 1 : i64, column = 1 : i64, end_line = 1 : i64, end_column = 2 : i64}}>
!b1 = !ac.bits<#w1>
!b8 = !ac.bits<#w8>
!b44 = !ac.bits<#w44>
!b64 = !ac.bits<#w64>
!Rows = !ac.table<[#w2], !b8>
!Pair = !ac.struct<"Pair">
!Record = !ac.struct<"Record">
module attributes {gfir.contract = 1 : i64} {
  ac.struct "Pair" fields [{name = "a", type = !b8}, {name = "b", type = !b8}]
  // Boundary occupies bits 60–67 between the two rows and the upper byte.
  ac.struct "Record" fields [{name = "stamp", type = !b64}, {name = "upper", type = !b8}, {name = "boundary", type = !b8}, {name = "rows", type = !Rows}, {name = "tail", type = !b44}]

  gfir.module @DecodeGray(%gray: !b8) -> (!b8, !b8)
      attributes {source_owner = {package = "", path = "record.py"}, input_names = ["gray"], output_names = ["binary", "inverted"]} {
    %four = "ac.bits.constant4"() {pattern = "00000100"} : () -> !b8
    %two = "ac.bits.constant4"() {pattern = "00000010"} : () -> !b8
    %one = "ac.bits.constant4"() {pattern = "00000001"} : () -> !b8
    %s4 = "ac.bits.binary"(%gray, %four) {opcode = "lshr"} : (!b8, !b8) -> !b8
    %p4 = "ac.bits.binary"(%gray, %s4) {opcode = "xor"} : (!b8, !b8) -> !b8
    %s2 = "ac.bits.binary"(%p4, %two) {opcode = "lshr"} : (!b8, !b8) -> !b8
    %p2 = "ac.bits.binary"(%p4, %s2) {opcode = "xor"} : (!b8, !b8) -> !b8
    %s1 = "ac.bits.binary"(%p2, %one) {opcode = "lshr"} : (!b8, !b8) -> !b8
    %binary = "ac.bits.binary"(%p2, %s1) {opcode = "xor"} : (!b8, !b8) -> !b8
    %inverted = "ac.bits.unary"(%binary) {opcode = "not"} : (!b8) -> !b8
    gfir.yield %binary, %inverted : !b8, !b8
  }

  gfir.module @Top(%ga: !b8, %gb: !b8, %chunk: !b8, %addr: !b1) -> (!Record, !Pair, !b8)
      attributes {source_owner = {package = "", path = "record.py"}, input_names = ["ga", "gb", "chunk", "addr"], output_names = ["old", "preview", "boundary"], domains = ["default"]} {
    %stamp = "ac.bits.constant4"() {pattern = "0110110101001010100100111011100000001111000101110101001011000110"} : () -> !b64
    %upper = "ac.bits.constant4"() {pattern = "11000011"} : () -> !b8
    %boundary = "ac.bits.constant4"() {pattern = "01001011"} : () -> !b8
    %byte = "ac.bits.constant4"() {pattern = "01010010"} : () -> !b8
    %tail = "ac.bits.constant4"() {pattern = "10100101101101100111110010001001110100011110"} : () -> !b44
    %rows = "ac.table.splat"(%byte) {shape = [#w2]} : (!b8) -> !Rows
    %initial = ac.struct.create(%stamp, %upper, %boundary, %rows, %tail) : (!b64, !b8, !b8, !Rows, !b44) -> !Record
    gfir.var @state init %initial : !Record

    gfir.instance @decode_a of @DecodeGray
    gfir.instance @decode_b of @DecodeGray
    %a, %inverted_a = gfir.call @decode_a(%ga) : (!b8) -> (!b8, !b8)
    %b, %inverted_b = gfir.call @decode_b(%gb) : (!b8) -> (!b8, !b8)
    %pair = ac.struct.create(%a, %b) : (!b8, !b8) -> !Pair
    gfir.rule @store(%view = %pair : !Pair, %high = %inverted_a : !b8, %middle = %chunk : !b8, %index = %addr : !b1, %data = %inverted_b : !b8) -> (!Pair) {
      gfir.write @state["upper"], %high : !b8
      gfir.write @state["boundary"], %middle : !b8
      gfir.write @state["rows"][%index : !b1], %data : !b8
      gfir.yield %view : !Pair
    }
    %old = gfir.read @state : !Record
    %preview = gfir.result @store[0] : !Pair
    %committed_byte = ac.struct.get %old["boundary"] : (!Record) -> !b8
    %committed_rows = ac.struct.get %old["rows"] : (!Record) -> !Rows
    gfir.yield %old, %preview, %committed_byte : !Record, !Pair, !b8
  }
  gfir.root @Top kind "module" {domains = [{name = "default", edge = "rising", clock = {generated = "pyc_clk"}, reset = {generated = "pyc_rst"}}]}
}
