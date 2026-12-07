!bit = !ac.bits<1>
!word = !ac.bits<9>
#owner = {package = "cdc", path = "fifo.py"}
#site = {site = {definition = @cdc.fifo.Buffer, ast_path = [{kind = "index", value = 0 : i64}]}, expansion = []}
module attributes {gfir.contract = 1 : i64, ac.source_units = [#owner]} {
  gfir.module @cdc.fifo.Buffer(%data: !word, %push: !bit, %pop: !bit, %wclk: !bit, %rclk: !bit, %wrst: !bit, %rrst: !bit) -> (!word, !bit, !bit)
      attributes {source_owner = #owner, input_names = ["data", "push", "pop", "wclk", "rclk", "wrst", "rrst"], output_names = ["head", "write_available", "read_available"], domains = ["W", "R"], ac.port_domains = {inputs = {pop = "R"}, outputs = {head = "R", read_available = "R"}}} {
    %head, %write_ready, %read_ready = "gfir.async_fifo"(%wclk, %rclk, %wrst, %rrst, %data, %push, %pop)
        {instance_name = "requests", occurrence = #site, depth = 4 : i64, write_domain = "W", read_domain = "R", write_edge = "posedge", read_edge = "posedge", write_reset_polarity = "high", read_reset_polarity = "high"} : (!bit, !bit, !bit, !bit, !word, !bit, !bit) -> (!word, !bit, !bit)
    gfir.yield %head, %write_ready, %read_ready : !word, !bit, !bit
  }
  gfir.root @cdc.fifo.Buffer kind "module" {domains = [{name = "W", edge = "rising", clock = {input = 3 : i64}, reset = {input = 5 : i64}}, {name = "R", edge = "rising", clock = {input = 4 : i64}, reset = {input = 6 : i64}}]}
}
