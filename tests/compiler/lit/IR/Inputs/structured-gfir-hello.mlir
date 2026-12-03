#w8 = #ac.static_expr<{kind = "literal", value = {kind = "integer", value = #ac.math_int<8>}, origin = {site = {definition = @HelloCounter, ast_path = []}, expansion = []}, location = {path = "hello_counter.py", line = 1 : i64, column = 1 : i64, end_line = 1 : i64, end_column = 2 : i64}}>
!b8 = !ac.bits<#w8>
#registration = {site = {definition = @HelloCounter, ast_path = [{kind = "index", value = 3 : i64}]}, expansion = []}
#obs_site = {site = {definition = @HelloCounter, ast_path = [{kind = "index", value = 4 : i64}]}, expansion = []}
#observation = {invocation = [], ordinal = 0 : i64, owner = "root", registration = #registration, site = #obs_site}
#spec = {event = "count", items = [{kind = "value", ordinal = 0 : i64}], level = "info"}
#log_span = {path = "hello_counter.py", line = 7 : i64, column = 5 : i64, end_line = 7 : i64, end_column = 24 : i64}
module attributes {gfir.contract = 1 : i64, gfir.profile = "pycircuit-v1"} {
  gfir.module @HelloCounter() -> ()
      attributes {source_owner = {package = "", path = "hello_counter.py"},
                  input_names = [], output_names = [], domains = ["default"]} {
    %zero = "ac.bits.constant4"() {pattern = "00000000"} : () -> !b8
    %count = gfir.var @count init %zero : !b8
    gfir.rule @increment(%count = %count : !ac.state<!b8>) -> () {
      %old = gfir.read %count : (!ac.state<!b8>) -> !b8
      %one = "ac.bits.constant4"() {pattern = "00000001"} : () -> !b8
      %next = "ac.bits.binary"(%old, %one) {opcode = "add"} : (!b8, !b8) -> !b8
      gfir.effect log (%old) {observation_id = #observation, location = #log_span, spec = #spec} : (!b8)
      gfir.write %count, %next : (!ac.state<!b8>, !b8) -> ()
      gfir.yield
    }
    gfir.yield
  }
  gfir.root @HelloCounter kind "system" {
    domains = [{name = "default", edge = "rising",
                clock = {generated = "pyc_clk"}, reset = {generated = "pyc_rst"}}],
    execution_policy = {reset = "strict"}
  }
}
