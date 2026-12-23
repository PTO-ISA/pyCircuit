!bit = !ac.bits<1>
!word = !ac.bits<9>
!T = !ac.type_param<@pycircuit.__builtins__.dffe_policy, "T">
#owner = {package = "reset_value", path = "fixture.py"}
#held = {site = {definition = @reset_value.fixture.Held, ast_path = [{kind = "index", value = 0 : i64}]}, expansion = []}
#writer = {site = {definition = @reset_value.fixture.Held, ast_path = [{kind = "index", value = 1 : i64}]}, expansion = []}
#check = {registration = #writer, check = #writer, obligation = 0 : i64}
#span = {path = "fixture.py", line = 1 : i64, column = 1 : i64, end_line = 1 : i64, end_column = 2 : i64}
#held_state = {owner = {instance_path = []}, declaration = #held, element = []}
module attributes {ac.stage = "final", ac.source_units = [#owner]} {
  "ac.module.import"() {
    sym_name = "pycircuit.__builtins__.dffe_policy", source_owner = {package = "pycircuit", path = "__builtins__.py"},
    parameters = [], type_parameters = ["T"], function_type = (!bit, !bit, !bit, !T, !T, !T) -> !T,
    input_names = ["clk", "rst", "en", "d", "init", "reset_value"], output_names = ["q"],
    semantic_kind = "hardware", primitive_kind = "dffe", ac.register_contract = 3 : i64,
    dependency_summary = [{output = {port = 0 : i64, path = []}, inputs = []}]
  } : () -> ()
  "ac.module"() ({
  ^bb0(%enable: !bit, %clk: !bit, %rst: !bit):
    %initial = "ac.bits.constant"() {value = #ac.math_int<5>} : () -> !word
    %reset_value = "ac.bits.constant"() {value = #ac.math_int<0>} : () -> !word
    %q = "ac.instance"(%clk, %rst, %enabled, %next, %initial, %reset_value) {
      callee = @pycircuit.__builtins__.dffe_policy, instance_name = "held", occurrence = #held,
      parameters = [], type_arguments = [!word], edge = "negedge", init_kind = "explicit",
      reset_kind = "async", reset_polarity = "low"
    } : (!bit, !bit, !bit, !word, !word, !word) -> !word
    %next, %enabled, %fire, %raw, %reached = "ac.rule"(%clk, %rst, %q, %enable) ({
    ^bb0(%clock: !bit, %reset: !bit, %old: !word, %allow: !bit):
      %one = "ac.bits.constant"() {value = #ac.math_int<1>} : () -> !bit
      %step = "ac.bits.constant"() {value = #ac.math_int<1>} : () -> !word
      %sum = "ac.bits.binary"(%old, %step) {opcode = "add"} : (!word, !word) -> !word
      %admit = "ac.bits.compare"(%allow, %one) {predicate = "case_eq"} : (!bit, !bit) -> !bit
      %zero = "ac.bits.constant"() {value = #ac.math_int<0>} : () -> !bit
      %reset_active = "ac.bits.compare"(%reset, %zero) {predicate = "case_eq"} : (!bit, !bit) -> !bit
      %reset_inactive = "ac.bits.unary"(%reset_active) {opcode = "not"} : (!bit) -> !bit
      %run = "ac.bits.binary"(%admit, %reset_inactive) {opcode = "and"} : (!bit, !bit) -> !bit
      %write = "ac.bits.binary"(%run, %one) {opcode = "and"} : (!bit, !bit) -> !bit
      "ac.yield"(%sum, %write, %run, %allow, %one) : (!word, !bit, !bit, !bit, !bit) -> ()
    }) {
      name = "increment", occurrence = #writer, ac.required_checks = [{id = #check, kind = "guard_known", location = #span}],
      ac.sampled_admission = {clock_capture = 0 : i64, edge = "negedge", resets = [{capture = 1 : i64, kind = "async", polarity = "low"}],
        fire_result = 2 : i64, reset_masked = true, controls = [{kind = "callable_guard", id = #check, invocation = [], predecessor = -1 : i64, path = {}}],
        body_checks = [], observations = []}
    } : (!bit, !bit, !word, !bit) -> (!word, !bit, !bit, !bit, !bit)
    "ac.expect"(%raw, %reached, %clk, %rst) {kind = "guard_known", location = #span, ac.check_id = #check} : (!bit, !bit, !bit, !bit) -> ()
    "ac.yield"(%q) : (!word) -> ()
  }) {
    sym_name = "reset_value.fixture.Held", source_owner = #owner, parameters = [], type_parameters = [],
    function_type = (!bit, !bit, !bit) -> !word, input_names = ["enable", "pyc_clk", "pyc_rst"], output_names = ["q"],
    ac.domain_inputs = {clock = 1 : i64, reset = 2 : i64}, ac.domain_params = ["D"], ac.default_domain = "D",
    ac.domain_clock_inputs = {D = 1 : i32},
    ac.transaction_wiring = {states = [#held], incoming = [], writers = [
      {registration = #writer, ordinary_results = 0 : i64, candidates = [{state = #held_state, data = 0 : i64, enable = 1 : i64}]}
    ]}
  } : () -> ()
  "ac.system"() {entry = {callee = @reset_value.fixture.Held, parameters = [], type_arguments = []}, domain = "default"} : () -> ()
}
