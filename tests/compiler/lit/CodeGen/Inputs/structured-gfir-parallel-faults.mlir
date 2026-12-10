#loc = {path = "parallel_feedback.py", line = 1 : i64, column = 1 : i64, end_line = 1 : i64, end_column = 2 : i64}
#origin = {site = {definition = @Feedback, ast_path = []}, expansion = []}
#one = #ac.static_expr<{kind = "literal", location = #loc, origin = #origin, value = {kind = "integer", value = #ac.math_int<1>}}>
#eight = #ac.static_expr<{kind = "literal", location = #loc, origin = #origin, value = {kind = "integer", value = #ac.math_int<8>}}>
#state_width = #ac.static_expr<{kind = "literal", location = #loc, origin = #origin, value = {kind = "integer", value = #ac.math_int<128>}}>
#zero = #ac.static_expr<{kind = "literal", location = #loc, origin = #origin, value = {kind = "integer", value = #ac.math_int<0>}}>
!bit = !ac.bits<#one>
!byte = !ac.bits<#eight>
!state = !ac.bits<#state_width>

module attributes {gfir.contract = 1 : i64} {
  gfir.primitive @Fifo native "fifo" version 1
      {element = !byte, depth = 1 : i64, latency = 1 : i64, ready_policy = "local_occupancy"}
  gfir.primitive @Memory native "memory" version 1
      {kind = "sync_mem", element = !byte, depth = 2 : i64, access = "raw"}

  gfir.module @Cell(%peer: !state, %salt: !state, %enable: !bit, %tag: !byte, %fifo_en: !bit, %mem_en: !bit) -> (!state, !state, !byte)
      attributes {source_owner = {package = "", path = "parallel_feedback.py"},
                  input_names = ["peer", "salt", "enable", "tag", "fifo_en", "mem_en"],
                  output_names = ["previous", "transformed", "selected"], domains = ["default"]} {
    %low = "ac.bits.constant"() {value = #zero} : () -> !bit
    %zero_byte = "ac.bits.constant"() {value = #zero} : () -> !byte
    %initial = "ac.bits.constant"() {value = #zero} : () -> !state
    gfir.var @state init %initial : !state
    gfir.instance @fifo of @Fifo
    %ready = gfir.call @fifo["raw_in"](%fifo_en, %zero_byte) : (!bit, !byte) -> !bit
    gfir.instance @memory of @Memory
    %response = gfir.call @memory["raw"](%low, %low, %mem_en, %low, %zero_byte, %low) : (!bit, !bit, !bit, !bit, !byte, !bit) -> !byte

    gfir.rule @compute(%input = %peer : !state, %mix = %salt : !state) -> (!state) {
      %seed = "ac.bits.binary"(%input, %mix) {opcode = "add"} : (!state, !state) -> !state
      %sum = "ac.bits.binary"(%seed, %mix) {opcode = "add"} : (!state, !state) -> !state
      %result = "ac.bits.binary"(%sum, %mix) {opcode = "xor"} : (!state, !state) -> !state
      gfir.write @state, %result : !state
      gfir.yield %result : !state
    }
    gfir.rule @select_tag(%allowed = %enable : !bit, %data = %tag : !byte) -> (!byte) {
      gfir.guard %allowed : !bit
      gfir.yield %data : !byte
    }
    %previous = gfir.read @state : !state
    %transformed = gfir.result @compute[0] : !state
    %selected = gfir.result @select_tag[0] : !byte
    gfir.yield %previous, %transformed, %selected : !state, !state, !byte
  }

  gfir.module @Feedback(%mix_left: !state, %mix_right: !state, %guard_left: !bit, %guard_right: !bit,
                        %tag_left: !byte, %tag_right: !byte, %fault_left: !bit, %fault_right: !bit)
      -> (!state, !state, !state, !state, !byte, !byte)
      attributes {source_owner = {package = "", path = "parallel_feedback.py"},
                  input_names = ["mix_left", "mix_right", "guard_left", "guard_right", "tag_left", "tag_right", "fault_left", "fault_right"],
                  output_names = ["old_left", "old_right", "next_left", "next_right", "out_left", "out_right"],
                  domains = ["default"]} {
    %low = "ac.bits.constant"() {value = #zero} : () -> !bit
    gfir.instance @first of @Cell
    gfir.instance @second of @Cell
    %old_left, %next_left, %out_left = gfir.call @first(%old_right, %mix_left, %guard_left, %tag_left, %low, %fault_left)
        : (!state, !state, !bit, !byte, !bit, !bit) -> (!state, !state, !byte)
    %old_right, %next_right, %out_right = gfir.call @second(%old_left, %mix_right, %guard_right, %tag_right, %fault_right, %low)
        : (!state, !state, !bit, !byte, !bit, !bit) -> (!state, !state, !byte)
    gfir.yield %old_left, %old_right, %next_left, %next_right, %out_left, %out_right : !state, !state, !state, !state, !byte, !byte
  }

  gfir.root @Feedback kind "module" {
    domains = [{name = "default", edge = "rising", clock = {generated = "pyc_clk"}, reset = {generated = "pyc_rst"}}]
  }
}
