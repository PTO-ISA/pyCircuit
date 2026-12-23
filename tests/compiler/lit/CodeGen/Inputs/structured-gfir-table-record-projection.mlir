#four = #ac.static_expr<{kind = "literal", value = {kind = "integer", value = #ac.math_int<4>}}>
!Packet = !ac.struct<"behavioral_table_record_projection.Packet">
!Rows = !ac.table<[#four], !Packet>
module attributes {gfir.contract = 1 : i64} {
  ac.struct "behavioral_table_record_projection.Packet" fields [{name = "tag", type = !ac.bits<8>}, {name = "data", type = !ac.bits<32>}]
  gfir.module @behavioral_table_record_projection.Buffer(%write: !ac.bits<1>, %index: !ac.bits<2>, %data: !Packet) -> (!Packet, !Packet)
      attributes {domains = ["default"], input_names = ["write", "index", "value"], output_names = ["result", "mixed"], source_owner = {package = "", path = "behavioral_table_record_projection.py"}} {
    %zero_tag = "ac.bits.constant"() {value = #ac.math_int<0>} : () -> !ac.bits<8>
    %zero_data = "ac.bits.constant"() {value = #ac.math_int<0>} : () -> !ac.bits<32>
    %zero = ac.struct.create(%zero_tag, %zero_data) : (!ac.bits<8>, !ac.bits<32>) -> !Packet
    %initial = "ac.table.splat"(%zero) {shape = [#four]} : (!Packet) -> !Rows
    gfir.var @entries init %initial : !Rows
    gfir.rule @update(%enabled = %write : !ac.bits<1>, %address = %index : !ac.bits<2>, %packet = %data : !Packet) -> () {
      gfir.if %enabled : !ac.bits<1> -> () {
        gfir.write @entries[%address : !ac.bits<2>], %packet : !Packet
        gfir.yield
      } else {
        gfir.yield
      }
      gfir.yield
    }
    %rows = gfir.read @entries : !Rows
    %selected, %in_range = "ac.table.get"(%rows, %index) : (!Rows, !ac.bits<2>) -> (!Packet, !ac.bits<1>)
    %transformed = "ac.table.map"(%rows) ({
    ^bb0(%ordinal: !ac.bits<2>, %row: !Packet):
      %tag = ac.struct.get %row["tag"] : (!Packet) -> !ac.bits<8>
      %row_data = ac.struct.get %row["data"] : (!Packet) -> !ac.bits<32>
      %low = "ac.bits.resize"(%row_data) {mode = "trunc"} : (!ac.bits<32>) -> !ac.bits<8>
      %wide = "ac.bits.resize"(%tag) {mode = "zext"} : (!ac.bits<8>) -> !ac.bits<32>
      %next_tag = "ac.bits.binary"(%tag, %low) {opcode = "xor"} : (!ac.bits<8>, !ac.bits<8>) -> !ac.bits<8>
      %next_data = "ac.bits.binary"(%row_data, %wide) {opcode = "xor"} : (!ac.bits<32>, !ac.bits<32>) -> !ac.bits<32>
      %next = ac.struct.create(%next_tag, %next_data) : (!ac.bits<8>, !ac.bits<32>) -> !Packet
      "ac.yield"(%next) : (!Packet) -> ()
    }) {shape = [#four], operandSegmentSizes = array<i32: 1, 0>} : (!Rows) -> !Rows
    %mixed, %mixed_range = "ac.table.get"(%transformed, %index) : (!Rows, !ac.bits<2>) -> (!Packet, !ac.bits<1>)
    gfir.yield %selected, %mixed : !Packet, !Packet
  }
  gfir.root @behavioral_table_record_projection.Buffer kind "module" {domains = [{clock = {generated = "pyc_clk"}, edge = "rising", name = "default", reset = {generated = "pyc_rst"}}]}
}
