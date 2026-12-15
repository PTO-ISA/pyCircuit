#w1 = #ac.static_expr<{kind = "literal", value = {kind = "integer", value = #ac.math_int<1>}, origin = {site = {definition = @Transfer, ast_path = []}, expansion = []}, location = {path = "transfer.py", line = 1 : i64, column = 1 : i64, end_line = 1 : i64, end_column = 1 : i64}}>
#w4 = #ac.static_expr<{kind = "literal", value = {kind = "integer", value = #ac.math_int<4>}, origin = {site = {definition = @Transfer, ast_path = []}, expansion = []}, location = {path = "transfer.py", line = 1 : i64, column = 1 : i64, end_line = 1 : i64, end_column = 1 : i64}}>
!bit = !ac.bits<#w1>
!word = !ac.bits<#w4>
module attributes {gfir.contract = 1 : i64} {
  gfir.primitive @Slot native "fifo" version 1
      {element = !word, depth = 1 : i64, latency = 1 : i64, ready_policy = "local_occupancy"}
  gfir.module @Choose(%use_head: !bit, %incoming: !word, %head: !word) -> (!word, !word)
      attributes {source_owner = {package = "", path = "transfer.py"},
                  input_names = ["use_head", "incoming", "head"], output_names = ["chosen", "saved"],
                  domains = ["default"]} {
    %zero = "ac.bits.constant4"() {pattern = "0000"} : () -> !word
    gfir.var @saved init %zero : !word
    gfir.rule @record(%data = %incoming : !word) -> () {
      gfir.write @saved, %data : !word
      gfir.yield
    }
    %saved = gfir.read @saved : !word
    %chosen = "ac.bits.select"(%use_head, %head, %incoming) : (!bit, !word, !word) -> !word
    gfir.yield %chosen, %saved : !word, !word
  }
  gfir.module @ReadHead(%head: !word) -> (!bit)
      attributes {source_owner = {package = "", path = "transfer.py"},
                  input_names = ["head"], output_names = ["bit"], domains = ["default"]} {
    gfir.rule @decode(%value = %head : !word) -> (!bit) {
      %bit = "ac.bits.extract"(%value) {low = #w1} : (!word) -> !bit
      gfir.yield %bit : !bit
    }
    %bit = gfir.result @decode[0] : !bit
    gfir.yield %bit : !bit
  }
  gfir.module @Transfer(%offer: !bit, %incoming: !word, %use_head: !bit, %take: !bit)
      -> (!word, !bit, !bit, !word, !word, !bit, !bit)
      attributes {source_owner = {package = "", path = "transfer.py"},
                  input_names = ["offer", "incoming", "use_head", "take"],
                  output_names = ["chosen", "ready", "valid", "head", "saved", "head_bit", "incoming_bit"],
                  domains = ["default"]} {
    gfir.instance @choose of @Choose
    gfir.instance @read_head of @ReadHead
    gfir.instance @read_incoming of @ReadHead
    gfir.instance @slot of @Slot
    %valid, %head = gfir.call @slot["raw_out"](%take) : (!bit) -> (!bit, !word)
    %chosen, %saved = gfir.call @choose(%use_head, %incoming, %head) : (!bit, !word, !word) -> (!word, !word)
    %ready = gfir.call @slot["raw_in"](%offer, %chosen) : (!bit, !word) -> !bit
    %head_bit = gfir.call @read_head(%head) : (!word) -> !bit
    %incoming_bit = gfir.call @read_incoming(%incoming) : (!word) -> !bit
    gfir.yield %chosen, %ready, %valid, %head, %saved, %head_bit, %incoming_bit
        : !word, !bit, !bit, !word, !word, !bit, !bit
  }
  gfir.root @Transfer kind "module" {
    domains = [{name = "default", edge = "rising",
                clock = {generated = "pyc_clk"}, reset = {generated = "pyc_rst"}}]
  }
}
