#loc = {path = "forward.py", line = 1 : i64, column = 1 : i64, end_line = 1 : i64, end_column = 2 : i64}
#origin = {site = {definition = @Queue, ast_path = []}, expansion = []}
#w1 = #ac.static_expr<{kind = "literal", location = #loc, origin = #origin, value = {kind = "integer", value = #ac.math_int<1>}}>
#w8 = #ac.static_expr<{kind = "literal", location = #loc, origin = #origin, value = {kind = "integer", value = #ac.math_int<8>}}>
!bit = !ac.bits<#w1>
!byte = !ac.bits<#w8>

module attributes {gfir.contract = 1 : i64} {
  gfir.primitive @Fifo native "fifo" version 1
      {element = !byte, depth = 6 : i64, latency = 3 : i64, ready_policy = "local_occupancy"}
  gfir.module @Queue(%offer: !bit, %data: !byte, %take: !bit) -> (!bit, !bit, !byte)
      attributes {source_owner = {package = "", path = "forward.py"},
                  input_names = ["offer", "data", "take"],
                  output_names = ["ready", "valid", "head"], domains = ["default"]} {
    gfir.instance @source of @Fifo
    gfir.instance @sink of @Fifo
    %ready = gfir.call @source["raw_in"](%offer, %data) : (!bit, !byte) -> !bit
    %valid, %head = gfir.call @source["raw_out"](%take) : (!bit) -> (!bit, !byte)
    %sink_ready = gfir.call @sink["raw_in"](%valid, %head) : (!bit, !byte) -> !bit
    %sink_valid, %sink_head = gfir.call @sink["raw_out"](%take) : (!bit) -> (!bit, !byte)
    gfir.yield %ready, %sink_valid, %sink_head : !bit, !bit, !byte
  }
  gfir.root @Queue kind "module" {domains = [
    {name = "default", edge = "rising", clock = {generated = "pyc_clk"}, reset = {generated = "pyc_rst"}}
  ]}
}
