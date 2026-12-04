#loc = {path = "retry.py", line = 1 : i64, column = 1 : i64, end_line = 1 : i64, end_column = 2 : i64}
#origin = {site = {definition = @Retry, ast_path = []}, expansion = []}
#one = #ac.static_expr<{kind = "literal", location = #loc, origin = #origin, value = {kind = "integer", value = #ac.math_int<1>}}>
#width = #ac.static_expr<{kind = "literal", location = #loc, origin = #origin, value = {kind = "integer", value = #ac.math_int<128>}}>
!bit = !ac.bits<#one>
!word = !ac.bits<#width>

module attributes {gfir.contract = 1 : i64} {
  gfir.primitive @Fifo native "fifo" version 1
      {element = !bit, depth = 1 : i64, latency = 1 : i64, ready_policy = "local_occupancy"}
  gfir.module @Relay(%gate: !bit, %data: !word, %mask: !word) -> (!bit, !word)
      attributes {source_owner = {package = "", path = "retry.py"}, input_names = ["gate", "data", "mask"],
                  output_names = ["forwarded", "preview"], domains = ["default"]} {
    gfir.rule @preview(%data = %data : !word, %mask = %mask : !word) -> (!word) {
      %value = "ac.bits.binary"(%data, %mask) {opcode = "xor"} : (!word, !word) -> !word
      gfir.yield %value : !word
    }
    %snapshot = gfir.result @preview[0] : !word
    gfir.yield %gate, %snapshot : !bit, !word
  }
  gfir.module @Consumer(%gate: !bit, %bad: !bit, %data: !word, %mask: !word) -> (!bit, !word)
      attributes {source_owner = {package = "", path = "retry.py"}, input_names = ["gate", "bad", "data", "mask"],
                  output_names = ["accepted", "preview"], domains = ["default"]} {
    %low = "ac.bits.constant4"() {pattern = "0"} : () -> !bit
    gfir.var @accepted init %low : !bit
    gfir.instance @queue of @Fifo
    %ready = gfir.call @queue["raw_in"](%bad, %low) : (!bit, !bit) -> !bit
    gfir.rule @accept(%gate = %gate : !bit) -> () {
      gfir.guard %gate : !bit
      %high = "ac.bits.constant4"() {pattern = "1"} : () -> !bit
      gfir.write @accepted, %high : !bit
      gfir.yield
    }
    gfir.rule @preview(%data = %data : !word, %mask = %mask : !word) -> (!word) {
      %value = "ac.bits.binary"(%data, %mask) {opcode = "xor"} : (!word, !word) -> !word
      gfir.yield %value : !word
    }
    %accepted = gfir.read @accepted : !bit
    %snapshot = gfir.result @preview[0] : !word
    gfir.yield %accepted, %snapshot : !bit, !word
  }
  gfir.module @Retry(%allow: !bit, %bad: !bit, %data: !word, %mask: !word) -> (!bit, !word, !word)
      attributes {source_owner = {package = "", path = "retry.py"}, input_names = ["allow", "bad", "data", "mask"],
                  output_names = ["accepted", "consumer_preview", "relay_preview"], domains = ["default"]} {
    gfir.rule @offer(%allow = %allow : !bit) -> (!bit) {
      gfir.guard %allow : !bit
      %high = "ac.bits.constant4"() {pattern = "1"} : () -> !bit
      gfir.yield %high : !bit
    }
    %offer = gfir.result @offer[0] : !bit
    // The gate can be read before the Relay's independent preview inputs arrive.
    %added = "ac.bits.binary"(%data, %mask) {opcode = "add"} : (!word, !word) -> !word
    %mixed = "ac.bits.binary"(%added, %mask) {opcode = "xor"} : (!word, !word) -> !word
    %adjusted = "ac.bits.binary"(%mixed, %mask) {opcode = "add"} : (!word, !word) -> !word
    gfir.instance @relay of @Relay
    gfir.instance @consumer of @Consumer
    %gate, %relay_result = gfir.call @relay(%offer, %adjusted, %mask) : (!bit, !word, !word) -> (!bit, !word)
    %accepted, %consumer_result = gfir.call @consumer(%gate, %bad, %data, %mask) : (!bit, !bit, !word, !word) -> (!bit, !word)
    gfir.yield %accepted, %consumer_result, %relay_result : !bit, !word, !word
  }
  gfir.root @Retry kind "module" {
    domains = [{name = "default", edge = "rising", clock = {generated = "pyc_clk"}, reset = {generated = "pyc_rst"}}]
  }
}
