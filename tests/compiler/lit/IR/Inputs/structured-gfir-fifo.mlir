#w1 = #ac.static_expr<{kind = "literal", value = {kind = "integer", value = #ac.math_int<1>}, origin = {site = {definition = @Response, ast_path = []}, expansion = []}, location = {path = "response.py", line = 1 : i64, column = 1 : i64, end_line = 1 : i64, end_column = 1 : i64}}>
#w16 = #ac.static_expr<{kind = "literal", value = {kind = "integer", value = #ac.math_int<16>}, origin = {site = {definition = @Response, ast_path = []}, expansion = []}, location = {path = "response.py", line = 1 : i64, column = 1 : i64, end_line = 1 : i64, end_column = 1 : i64}}>
!b1 = !ac.bits<#w1>
!word = !ac.bits<#w16>
!FifoResult = !ac.struct<"FifoResult">
!QueueOfWord = !ac.queue<!word>
#receive_registration = {site = {definition = @receive, ast_path = [{kind = "index", value = 2 : i64}]}, expansion = []}
#receive_site = {site = {definition = @receive, ast_path = [{kind = "index", value = 3 : i64}]}, expansion = []}
#receive_observation = {invocation = [], ordinal = 0 : i64, owner = "root", registration = #receive_registration, site = #receive_site}
#receive_span = {path = "response.py", line = 21 : i64, column = 5 : i64, end_line = 21 : i64, end_column = 31 : i64}
#receive_spec = {event = "status", items = [{kind = "value", ordinal = 0 : i64}, {kind = "value", ordinal = 1 : i64}, {kind = "value", ordinal = 2 : i64}], level = "info"}
module attributes {gfir.contract = 1 : i64, gfir.profile = "pycircuit-v1"} {
  ac.struct "FifoResult" fields [{name = "result", type = !word}, {name = "head", type = !word}]
  gfir.module @Response(%inject_data: !word, %inject_valid: !b1, %take: !b1) -> (!FifoResult)
      attributes {source_owner = {package = "", path = "response.py"},
                  input_names = ["inject_data", "inject_valid", "take"], output_names = ["result"], domains = ["default"]} {
    %feed = gfir.queue @feed element !word depth 1 latency 1 policy "local_occupancy" in(%inject_valid : !b1, %inject_data : !word)
    %ingress = gfir.queue @ingress element !word depth 1 latency 1 policy "local_occupancy"
    %egress = gfir.queue @egress element !word depth 2 latency 1 policy "downstream_pop" out(%take : !b1)
    gfir.rule @send(%feed = %feed : !QueueOfWord, %ingress = %ingress : !QueueOfWord) -> () {
      %value = gfir.call %feed["pop"]() : (!QueueOfWord) -> (!word)
      gfir.call %ingress["push"](%value) : (!QueueOfWord, !word) -> ()
      gfir.yield
    }
    gfir.rule @transfer(%ingress = %ingress : !QueueOfWord, %egress = %egress : !QueueOfWord) -> () {
      %value = gfir.call %ingress["pop"]() : (!QueueOfWord) -> (!word)
      gfir.call %egress["push"](%value) : (!QueueOfWord, !word) -> ()
      gfir.yield
    }
    gfir.rule @receive(%late = %take : !b1, %egress = %egress : !QueueOfWord,
                   %ingress = %ingress : !QueueOfWord) -> (!word) {
      %value = gfir.call %egress["pop"]() : (!QueueOfWord) -> (!word)
      %ready, %valid, %data = gfir.call %ingress["status"]() : (!QueueOfWord) -> (!b1, !b1, !word)
      gfir.effect log (%ready, %valid, %data) {observation_id = #receive_observation, location = #receive_span, spec = #receive_spec} : (!b1, !b1, !word)
      // Popping egress does not return credit until this whole Rule admits.
      gfir.guard %late : !b1
      gfir.yield %value : !word
    }
    %result = gfir.result @receive[0] : !word
    %head = gfir.call %ingress["peek"]() : (!QueueOfWord) -> (!word)
    %out = ac.struct.create(%result, %head) : (!word, !word) -> !FifoResult
    gfir.yield %out : !FifoResult
  }
  gfir.root @Response kind "module" {domains = [{name = "default", edge = "rising", clock = {generated = "pyc_clk"}, reset = {generated = "pyc_rst"}}]}
}
