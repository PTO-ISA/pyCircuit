// Disjoint edits compose into one candidate; a later overlapping write reads
// that candidate before the driver commits or discards the proposal.
// RUN: %pycircuit_opt %s --gfir-verify --mlir-print-debuginfo -o %t.gfir
// RUN: %pycircuit_emit %t.gfir --input-stage gfir --target cpp > %t.behavior.json
// RUN: %pycircuit_opt %t.gfir --gfir-to-hwir --ac-verify-hardware -o %t.hwir
// RUN: %pycircuit_emit %t.hwir --target cpp > %t.final.json
// RUN: RTLIB="$(dirname %pycircuit_emit)/../runtime/libpyc6_runtime.a"; if test ! -f "$RTLIB"; then RTLIB="$(dirname %pycircuit_emit)/../lib/libpyc6_runtime.a"; fi; for mode in behavior final; do %python %inputs/unpack_bundle.py %t.$mode.json %t.$mode && %cxx -std=c++20 -pthread -I%include -I%t.$mode %inputs/structured-gfir-disjoint-writes.cpp @%t.$mode/sources.rsp "$RTLIB" -o %t.$mode.exe && %t.$mode.exe || exit; done
// RUN: %if rtl-four-state-parameter-types %{ \
// RUN:   %pycircuit_emit %t.hwir --target verilog --format source --rtl-mode physical > %t.sv && \
// RUN:   %iverilog -g2012 -s tb -o %t.vvp %t.sv %include/verilog/dff.v %include/verilog/dffe.v %inputs/structured-gfir-disjoint-writes.sv && \
// RUN:   %vvp %t.vvp %} %else %{ : %}

#loc = {path = "edits.py", line = 1 : i64, column = 1 : i64, end_line = 1 : i64, end_column = 2 : i64}
#origin = {site = {definition = @Top, ast_path = []}, expansion = []}
#zero = #ac.static_expr<{kind = "literal", location = #loc, origin = #origin, value = {kind = "integer", value = #ac.math_int<0>}}>
#w1 = #ac.static_expr<{kind = "literal", location = #loc, origin = #origin, value = {kind = "integer", value = #ac.math_int<1>}}>
#w3 = #ac.static_expr<{kind = "literal", location = #loc, origin = #origin, value = {kind = "integer", value = #ac.math_int<3>}}>
#w8 = #ac.static_expr<{kind = "literal", location = #loc, origin = #origin, value = {kind = "integer", value = #ac.math_int<8>}}>
!b1 = !ac.bits<#w1>
!b3 = !ac.bits<#w3>
!b8 = !ac.bits<#w8>
!Rows = !ac.table<[#w3], !b8>
!State = !ac.struct<"State">

module attributes {gfir.contract = 1 : i64} {
  ac.struct "State" fields [{name = "tag", type = !b8}, {name = "rows", type = !Rows}, {name = "checksum", type = !b8}]
  gfir.module @Top(%raw: !b3, %data: !b8) -> (!b8, !Rows, !b8, !b1)
      attributes {source_owner = {package = "", path = "edits.py"}, input_names = ["raw", "data"], output_names = ["tag", "rows", "checksum", "in_range"], domains = ["default"]} {
    %initial = "ac.bits.constant4"() {pattern = "01010001"} : () -> !b8
    %rows0 = "ac.table.splat"(%initial) {shape = [#w3]} : (!b8) -> !Rows
    %state0 = ac.struct.create(%initial, %rows0, %initial) : (!b8, !Rows, !b8) -> !State
    gfir.var @state init %state0 : !State
    gfir.rule @store(%raw_index = %raw : !b3, %value = %data : !b8) -> () {
      %seed = "ac.bits.constant4"() {pattern = "00111000"} : () -> !b8
      %low = "ac.bits.extract"(%raw_index) {low = #zero} : (!b3) -> !b1
      %index = "ac.bits.resize"(%low) {mode = "zext"} : (!b1) -> !b3
      gfir.write @state["checksum"], %seed : !b8
      gfir.write @state["tag"], %value : !b8
      gfir.write @state["rows"][%index : !b3], %value : !b8
      %candidate = gfir.read @state : !State
      %tag = ac.struct.get %candidate["tag"] : (!State) -> !b8
      %checksum = ac.struct.get %candidate["checksum"] : (!State) -> !b8
      %sum = "ac.bits.binary"(%tag, %checksum) {opcode = "xor"} : (!b8, !b8) -> !b8
      gfir.write @state["checksum"], %sum : !b8
      gfir.yield
    }
    %state = gfir.read @state : !State
    %tag = ac.struct.get %state["tag"] : (!State) -> !b8
    %rows = ac.struct.get %state["rows"] : (!State) -> !Rows
    %checksum = ac.struct.get %state["checksum"] : (!State) -> !b8
    %row, %range = "ac.table.get"(%rows, %raw) : (!Rows, !b3) -> (!b8, !b1)
    gfir.yield %tag, %rows, %checksum, %range : !b8, !Rows, !b8, !b1
  }
  gfir.root @Top kind "module" {domains = [{name = "default", edge = "rising", clock = {generated = "pyc_clk"}, reset = {generated = "pyc_rst"}}]}
}
