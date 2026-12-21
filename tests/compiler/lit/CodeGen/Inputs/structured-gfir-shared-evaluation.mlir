// One prepared packet has two independent queue consumers and a field user.
// The committed row needs only the index. Its derived fields also need query.
// Publish both alongside a prepared packet field in the same status word.
#two = #ac.static_expr<{kind = "literal", value = {kind = "integer", value = #ac.math_int<2>}}>
!bit = !ac.bits<1>
!byte = !ac.bits<8>
!Rows = !ac.table<[#two], !byte>
!Packet = !ac.struct<"Packet">
!Status = !ac.struct<"Status">
module attributes {gfir.contract = 1 : i64} {
  ac.struct "Packet" fields [{name = "data", type = !byte}, {name = "tag", type = !byte}]
  ac.struct "Status" fields [{name = "projected", type = !byte}, {name = "row", type = !byte},
                              {name = "selected", type = !byte}, {name = "equal", type = !bit}]
  gfir.primitive @Slot native "fifo" version 1
      {element = !Packet, depth = 2 : i64, latency = 1 : i64, ready_policy = "local_occupancy"}
  gfir.module @Producer(%packet: !Packet, %index: !bit, %query: !byte)
      -> (!Packet, !byte, !byte, !bit)
      attributes {source_owner = {package = "", path = "shared.py"}, domains = ["default"],
                  input_names = ["packet", "index", "query"], output_names = ["prepared", "row", "selected", "equal"]} {
    %seven = "ac.bits.constant4"() {pattern = "00000111"} : () -> !byte
    %initial = "ac.table.splat"(%seven) {shape = [#two]} : (!byte) -> !Rows
    gfir.var @rows init %initial : !Rows
    gfir.rule @capture(%incoming = %packet : !Packet, %address = %index : !bit) -> (!Packet) {
      %data = ac.struct.get %incoming["data"] : (!Packet) -> !byte
      gfir.write @rows[%address : !bit], %data : !byte
      gfir.yield %incoming : !Packet
    }
    %prepared = gfir.result @capture[0] : !Packet
    %rows = gfir.read @rows : !Rows
    %row, %ok = "ac.table.get"(%rows, %index) : (!Rows, !bit) -> (!byte, !bit)
    %selected = "ac.bits.binary"(%row, %query) {opcode = "xor"} : (!byte, !byte) -> !byte
    %zero = "ac.bits.constant4"() {pattern = "00000000"} : () -> !byte
    %equal = "ac.bits.compare"(%selected, %zero) {predicate = "eq"} : (!byte, !byte) -> !bit
    gfir.yield %prepared, %row, %selected, %equal : !Packet, !byte, !byte, !bit
  }
  gfir.module @Top(%packet: !Packet, %index: !bit, %query: !byte, %offer: !bit,
                   %take_left: !bit, %take_right: !bit, %check: !bit)
      -> (!bit, !bit, !bit, !bit, !Packet, !Packet, !Status)
      attributes {source_owner = {package = "", path = "shared.py"}, domains = ["default"],
                  input_names = ["packet", "index", "query", "offer", "take_left", "take_right", "check"],
                  output_names = ["ready_left", "ready_right", "valid_left", "valid_right", "head_left", "head_right", "status"]} {
    gfir.instance @producer of @Producer
    gfir.instance @left of @Slot
    gfir.instance @right of @Slot
    %prepared, %row, %selected, %equal = gfir.call @producer(%packet, %index, %query) : (!Packet, !bit, !byte) -> (!Packet, !byte, !byte, !bit)
    %projected = ac.struct.get %prepared["data"] : (!Packet) -> !byte
    %status = ac.struct.create(%projected, %row, %selected, %equal) : (!byte, !byte, !byte, !bit) -> !Status
    %ready_left = gfir.call @left["raw_in"](%offer, %prepared) : (!bit, !Packet) -> !bit
    %ready_right = gfir.call @right["raw_in"](%offer, %prepared) : (!bit, !Packet) -> !bit
    %valid_left, %head_left = gfir.call @left["raw_out"](%take_left) : (!bit) -> (!bit, !Packet)
    %valid_right, %head_right = gfir.call @right["raw_out"](%take_right) : (!bit) -> (!bit, !Packet)
    gfir.rule @monitor(%condition = %check : !bit) -> () {
      gfir.guard %condition : !bit loc("shared.py":50:1)
      gfir.yield
    }
    gfir.yield %ready_left, %ready_right, %valid_left, %valid_right, %head_left, %head_right, %status : !bit, !bit, !bit, !bit, !Packet, !Packet, !Status
  }
  gfir.root @Top kind "module" {domains = [{name = "default", edge = "rising", clock = {generated = "pyc_clk"}, reset = {generated = "pyc_rst"}}]}
}
