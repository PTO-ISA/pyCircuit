// The FIFO consumes a complete computed Table. Its output is also reused by
// a nested Table of records whose children are selected by row and lane.
#two = #ac.static_expr<{kind = "literal", value = {kind = "integer", value = #ac.math_int<2>}}>
#four = #ac.static_expr<{kind = "literal", value = {kind = "integer", value = #ac.math_int<4>}}>
!bit = !ac.bits<1>
!index = !ac.bits<2>
!tag = !ac.bits<8>
!word = !ac.bits<32>
!Packet = !ac.struct<"Packet">
!Rows = !ac.table<[#four], !Packet>
!Group = !ac.struct<"Group">
!Groups = !ac.table<[#two], !Group>
!Checks = !ac.table<[#two], !word>
module attributes {gfir.contract = 1 : i64} {
  ac.struct "Packet" fields [{name = "tag", type = !tag}, {name = "data", type = !word}]
  ac.struct "Group" fields [{name = "children", type = !Rows}]
  gfir.primitive @Slot native "fifo" version 1
      {element = !Rows, depth = 1 : i64, latency = 1 : i64, ready_policy = "local_occupancy"}
  gfir.module @Receiver(%offer: !bit, %packet: !Packet, %take: !bit, %index: !index, %group: !bit)
      -> (!bit, !Packet, !word) attributes {domains = ["default"], input_names = ["offer", "packet", "take", "index", "group"], output_names = ["valid", "raw", "nested"], source_owner = {package = "", path = "receiver.py"}} {
    gfir.instance @slot of @Slot
    %rows = "ac.table.splat"(%packet) {shape = [#four]} : (!Packet) -> !Rows
    %ready = gfir.call @slot["raw_in"](%offer, %rows) : (!bit, !Rows) -> !bit
    %valid, %head = gfir.call @slot["raw_out"](%take) : (!bit) -> (!bit, !Rows)
    %selected, %selected_ok = "ac.table.get"(%head, %index) : (!Rows, !index) -> (!Packet, !bit)
    %lanes = "ac.table.map"(%head) ({
    ^bb0(%lane: !index, %old: !Packet):
      %tag = ac.struct.get %old["tag"] : (!Packet) -> !tag
      %data = ac.struct.get %old["data"] : (!Packet) -> !word
      %byte_lane = "ac.bits.resize"(%lane) {mode = "zext"} : (!index) -> !tag
      %word_lane = "ac.bits.resize"(%lane) {mode = "zext"} : (!index) -> !word
      %new_tag = "ac.bits.binary"(%tag, %byte_lane) {opcode = "xor"} : (!tag, !tag) -> !tag
      %new_data = "ac.bits.binary"(%data, %word_lane) {opcode = "xor"} : (!word, !word) -> !word
      %changed = ac.struct.create(%new_tag, %new_data) : (!tag, !word) -> !Packet
      "ac.yield"(%changed) : (!Packet) -> ()
    }) {shape = [#four], operandSegmentSizes = array<i32: 1, 0>} : (!Rows) -> !Rows
    %wrapper = ac.struct.create(%lanes) : (!Rows) -> !Group
    %groups = "ac.table.splat"(%wrapper) {shape = [#two]} : (!Group) -> !Groups
    %checks = "ac.table.map"(%groups, %index) ({
    ^bb0(%ordinal: !bit, %row: !Group, %address: !index):
      %children = ac.struct.get %row["children"] : (!Group) -> !Rows
      %child, %child_ok = "ac.table.get"(%children, %address) : (!Rows, !index) -> (!Packet, !bit)
      %child_tag = ac.struct.get %child["tag"] : (!Packet) -> !tag
      %child_data = ac.struct.get %child["data"] : (!Packet) -> !word
      %tag_word = "ac.bits.resize"(%child_tag) {mode = "zext"} : (!tag) -> !word
      %checksum = "ac.bits.binary"(%tag_word, %child_data) {opcode = "add"} : (!word, !word) -> !word
      "ac.yield"(%checksum) : (!word) -> ()
    }) {shape = [#two], operandSegmentSizes = array<i32: 1, 1>} : (!Groups, !index) -> !Checks
    %nested, %nested_ok = "ac.table.get"(%checks, %group) : (!Checks, !bit) -> (!word, !bit)
    gfir.yield %valid, %selected, %nested : !bit, !Packet, !word
  }
  gfir.root @Receiver kind "module" {domains = [{name = "default", edge = "rising", clock = {generated = "pyc_clk"}, reset = {generated = "pyc_rst"}}]}
}
