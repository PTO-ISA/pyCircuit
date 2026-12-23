#loc = {path = "queue_system.py", line = 1 : i64, column = 1 : i64, end_line = 1 : i64, end_column = 2 : i64}
#origin = {site = {definition = @QueueSystem, ast_path = []}, expansion = []}
#one = #ac.static_expr<{kind = "literal", location = #loc, origin = #origin, value = {kind = "integer", value = #ac.math_int<1>}}>
#eight = #ac.static_expr<{kind = "literal", location = #loc, origin = #origin, value = {kind = "integer", value = #ac.math_int<8>}}>
#width = #ac.static_expr<{kind = "literal", location = #loc, origin = #origin, value = {kind = "integer", value = #ac.math_int<32>}}>
#zero = #ac.static_expr<{kind = "literal", location = #loc, origin = #origin, value = {kind = "integer", value = #ac.math_int<0>}}>
#three = #ac.static_expr<{kind = "literal", location = #loc, origin = #origin, value = {kind = "integer", value = #ac.math_int<3>}}>
#five = #ac.static_expr<{kind = "literal", location = #loc, origin = #origin, value = {kind = "integer", value = #ac.math_int<5>}}>
#nine = #ac.static_expr<{kind = "literal", location = #loc, origin = #origin, value = {kind = "integer", value = #ac.math_int<9>}}>
!bit = !ac.bits<#one>
!byte = !ac.bits<#eight>
!word = !ac.bits<#width>

module attributes {gfir.contract = 1 : i64} {
  gfir.primitive @Fifo native "fifo" version 1
      {element = !word, depth = 1 : i64, latency = 1 : i64, ready_policy = "local_occupancy"}
  gfir.module @Lane(%data: !word, %delta: !word, %enable: !bit, %present: !bit) -> (!word, !bit)
      attributes {source_owner = {package = "", path = "queue_system.py"}, input_names = ["data", "delta", "enable", "present"],
                  output_names = ["payload", "active"], domains = ["default"]} {
    %initial = "ac.bits.constant"() {value = #three} : () -> !word
    gfir.var @state init %initial : !word
    %active = "ac.bits.binary"(%enable, %present) {opcode = "and"} : (!bit, !bit) -> !bit
    gfir.rule @update(%data = %data : !word, %delta = %delta : !word) -> () {
      %payload = "ac.bits.binary"(%data, %delta) {opcode = "add"} : (!word, !word) -> !word
      gfir.write @state, %payload : !word
      gfir.yield
    }
    %payload = gfir.read @state : !word
    gfir.yield %payload, %active : !word, !bit
  }
  gfir.module @Bank(%data: !word, %delta: !word, %enable: !bit, %present: !bit) -> (!word, !bit)
      attributes {source_owner = {package = "", path = "queue_system.py"}, input_names = ["data", "delta", "enable", "present"],
                  output_names = ["payload", "active"], domains = ["default"]} {
    gfir.instance @lane of @Lane
    %payload, %active = gfir.call @lane(%data, %delta, %enable, %present) : (!word, !word, !bit, !bit) -> (!word, !bit)
    gfir.yield %payload, %active : !word, !bit
  }
  gfir.module @QueueSystem() -> ()
      attributes {source_owner = {package = "", path = "queue_system.py"}, input_names = [], output_names = [], domains = ["default"]} {
    %zero_byte = "ac.bits.constant"() {value = #zero} : () -> !byte
    %one_byte = "ac.bits.constant"() {value = #one} : () -> !byte
    %bias = "ac.bits.constant"() {value = #three} : () -> !word
    %send_delta = "ac.bits.constant"() {value = #five} : () -> !word
    %receive_delta = "ac.bits.constant"() {value = #nine} : () -> !word
    %high = "ac.bits.constant4"() {pattern = "1"} : () -> !bit
    %unknown = "ac.bits.constant4"() {pattern = "x"} : () -> !bit
    %limit = "ac.bits.constant4"() {pattern = "00000100"} : () -> !byte
    %bound = "ac.bits.constant4"() {pattern = "00100000"} : () -> !byte
    gfir.var @count init %zero_byte : !byte
    %old = gfir.read @count : !byte
    gfir.rule @advance() -> () {
      %now = gfir.read @count : !byte
      %one = "ac.bits.constant"() {value = #one} : () -> !byte
      %next = "ac.bits.binary"(%now, %one) {opcode = "add"} : (!byte, !byte) -> !byte
      gfir.write @count, %next : !byte
      gfir.yield
    }
    // The receiver can prepare from the old queue head before this offer arrives.
    %wide = "ac.bits.resize"(%old) {mode = "zext"} : (!byte) -> !word
    %offer = "ac.bits.binary"(%wide, %bias) {opcode = "add"} : (!word, !word) -> !word
    %take = "ac.bits.compare"(%old, %one_byte) {predicate = "ne"} : (!byte, !byte) -> !bit

    gfir.instance @queue of @Fifo
    gfir.instance @sender of @Bank
    gfir.instance @receiver of @Bank
    %capacity = gfir.call @queue["raw_in"](%valid, %sent) : (!bit, !word) -> !bit
    %present, %head = gfir.call @queue["raw_out"](%ready) : (!bit) -> (!bit, !word)
    %sent, %valid = gfir.call @sender(%offer, %send_delta, %high, %high) : (!word, !word, !bit, !bit) -> (!word, !bit)
    %received, %ready = gfir.call @receiver(%head, %receive_delta, %take, %present) : (!word, !word, !bit, !bit) -> (!word, !bit)

    %sent_byte = "ac.bits.extract"(%sent) {low = #zero} : (!word) -> !byte
    %received_byte = "ac.bits.extract"(%received) {low = #zero} : (!word) -> !byte
    %head_byte = "ac.bits.extract"(%head) {low = #zero} : (!word) -> !byte
    gfir.rule @observe(%space = %capacity : !bit, %offered = %valid : !bit, %waiting = %present : !bit,
                       %accepted = %ready : !bit, %head = %head_byte : !byte, %value = %received_byte : !byte) -> () {
      gfir.effect log(%space, %offered, %waiting, %accepted, %head, %value)
          {spec = {event = "queue", level = "info", items = [{kind = "value", ordinal = 0 : i64}, {kind = "value", ordinal = 1 : i64},
                    {kind = "value", ordinal = 2 : i64}, {kind = "value", ordinal = 3 : i64}, {kind = "value", ordinal = 4 : i64},
                    {kind = "value", ordinal = 5 : i64}]}} : (!bit, !bit, !bit, !bit, !byte, !byte)
      gfir.effect report(%value) {spec = {name = "receiver"}} : (!byte)
      gfir.yield
    }
    %sum = "ac.bits.binary"(%sent_byte, %received_byte) {opcode = "add"} : (!byte, !byte) -> !byte
    %in_range = "ac.bits.compare"(%sum, %bound) {predicate = "ult"} : (!byte, !byte) -> !bit
    %before_limit = "ac.bits.compare"(%old, %limit) {predicate = "ult"} : (!byte, !byte) -> !bit
    %allowed = "ac.bits.select"(%before_limit, %high, %unknown) : (!bit, !bit, !bit) -> !bit
    gfir.rule @check(%data_ok = %in_range : !bit, %allowed = %allowed : !bit) -> () {
      gfir.guard %data_ok : !bit
      gfir.guard %allowed : !bit
      gfir.yield
    }
    gfir.yield
  }
  gfir.root @QueueSystem kind "system" {
    domains = [{name = "default", edge = "rising", clock = {generated = "pyc_clk"}, reset = {generated = "pyc_rst"}}],
    ac.system_samples = {rows = ["01", "11", "11", "00", "10", "10", "00", "10", "00", "10", "00", "10", "00", "10"], origin = #origin, location = #loc}
  }
}
