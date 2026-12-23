#loc = {path = "pipe.py", line = 1 : i64, column = 1 : i64, end_line = 1 : i64, end_column = 2 : i64}
#origin = {site = {definition = @Pipe, ast_path = []}, expansion = []}
#w1 = #ac.static_expr<{kind = "literal", location = #loc, origin = #origin, value = {kind = "integer", value = #ac.math_int<1>}}>
#w2 = #ac.static_expr<{kind = "literal", location = #loc, origin = #origin, value = {kind = "integer", value = #ac.math_int<2>}}>
#w8 = #ac.static_expr<{kind = "literal", location = #loc, origin = #origin, value = {kind = "integer", value = #ac.math_int<8>}}>
!bit = !ac.bits<#w1>
!byte = !ac.bits<#w8>
!rows = !ac.table<[#w2], !byte>
#owner = {package = "", path = "pipe.py"}

module attributes {gfir.contract = 1 : i64} {
  gfir.primitive @Fifo native "fifo" version 1
      {element = !byte, depth = 6 : i64, latency = 3 : i64, ready_policy = "local_occupancy"}

  // The monitor is sampled publicly every phase. Neither actor reads it.
  gfir.primitive @MonitorFifo native "fifo" version 1
      {element = !byte, depth = 2 : i64, latency = 1 : i64, ready_policy = "local_occupancy"}

  gfir.module @Sender(%offer: !bit, %data: !byte, %ready: !bit) -> (!bit, !byte)
      attributes {source_owner = #owner, input_names = ["offer", "data", "ready"], output_names = ["send", "payload"]} {
    %send = "ac.bits.binary"(%offer, %ready) {opcode = "and"} : (!bit, !bit) -> !bit
    gfir.yield %send, %data : !bit, !byte
  }
  gfir.module @Receiver(%valid: !bit, %head: !byte, %take: !bit) -> (!bit, !byte)
      attributes {source_owner = #owner, input_names = ["valid", "head", "take"], output_names = ["accept", "decoded"]} {
    %accept = "ac.bits.binary"(%valid, %take) {opcode = "and"} : (!bit, !bit) -> !bit
    %decoded = "ac.bits.unary"(%head) {opcode = "not"} : (!byte) -> !byte
    gfir.yield %accept, %decoded : !bit, !byte
  }
  gfir.module @Pipe(%offer: !bit, %data: !byte, %take: !bit, %monitorTake: !bit) -> (!bit, !bit, !byte, !byte, !bit, !bit, !byte, !rows)
      attributes {source_owner = #owner, input_names = ["offer", "fifoWindowLimit", "take", "monitorTake"], output_names = ["ready", "valid", "WindowInputs", "decoded", "monitorReady", "monitorValid", "monitorHead", "hostRows"], domains = ["default"]} {
    gfir.instance @sender of @Sender
    gfir.instance @receiver of @Receiver
    gfir.instance @queue of @Fifo
    gfir.instance @monitor of @MonitorFifo
    %send, %payload = gfir.call @sender(%offer, %data, %ready) : (!bit, !byte, !bit) -> (!bit, !byte)
    %ready = gfir.call @queue["raw_in"](%send, %payload) : (!bit, !byte) -> !bit
    %valid, %head = gfir.call @queue["raw_out"](%accept) : (!bit) -> (!bit, !byte)
    %accept, %decoded = gfir.call @receiver(%valid, %head, %take) : (!bit, !byte, !bit) -> (!bit, !byte)
    %monitorReady = gfir.call @monitor["raw_in"](%offer, %data) : (!bit, !byte) -> !bit
    %monitorValid, %monitorHead = gfir.call @monitor["raw_out"](%monitorTake) : (!bit) -> (!bit, !byte)
    %hostRows = "ac.table.splat"(%data) {shape = [#w2]} : (!byte) -> !rows
    gfir.yield %ready, %valid, %head, %decoded, %monitorReady, %monitorValid, %monitorHead, %hostRows : !bit, !bit, !byte, !byte, !bit, !bit, !byte, !rows
  }
  gfir.root @Pipe kind "module" {domains = [
    {name = "default", edge = "rising", clock = {generated = "pyc_clk"}, reset = {generated = "pyc_rst"}}
  ]}
}
