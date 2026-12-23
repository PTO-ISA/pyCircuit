// A final FIFO leaf with the builtin profile produced by Structured lowering.
// An ordinary final collection groups five allocations in one runtime family.
#owner = {package = "queues", path = "fixture.py"}
#queue = {site = {definition = @queues.fixture.Fifo, ast_path = []}, expansion = []}
#family = {site = {definition = @queues.fixture.Family, ast_path = []}, expansion = []}
#span = {path = "fixture.py", line = 1 : i64, column = 1 : i64, end_line = 1 : i64, end_column = 2 : i64}
#one = #ac.static_expr<{kind = "literal", origin = #queue, location = #span, value = {kind = "integer", value = #ac.math_int<1>}}>
#five = #ac.static_expr<{kind = "literal", value = {kind = "integer", value = #ac.math_int<5>}}>
!bit = !ac.bits<1>
!lanes = !ac.table<[#five], !bit>
!token = !ac.type_param<@pycircuit.__builtins__.fifo_local, "T">
module attributes {ac.stage = "final", ac.source_units = [#owner]} {
  "ac.module.import"() {
    sym_name = "pycircuit.__builtins__.fifo_local",
    primitive_kind = "fifo_local", semantic_kind = "hardware",
    source_owner = {package = "pycircuit", path = "__builtins__.py"},
    parameters = [{name = "DEPTH", type = !ac.math_int}, {name = "AVAILABILITY_LATENCY", type = !ac.math_int}],
    type_parameters = ["T"], function_type = (!bit, !bit, !bit, !token, !bit) -> (!bit, !bit, !token, !bit),
    input_names = ["clk", "rst", "in_valid", "in_data", "out_ready"],
    output_names = ["ready", "valid", "data", "local_capacity"],
    dependency_summary = [{inputs = [], output = {path = [], port = 0 : i64}},
      {inputs = [], output = {path = [], port = 1 : i64}},
      {inputs = [], output = {path = [], port = 2 : i64}},
      {inputs = [], output = {path = [], port = 3 : i64}}]
  } : () -> ()
  "ac.module"() ({
  ^bb0(%valid: !bit, %data: !bit, %take: !bit, %clock: !bit, %reset: !bit):
    %queue:4 = "ac.instance"(%clock, %reset, %valid, %data, %take) {
      callee = @pycircuit.__builtins__.fifo_local, instance_name = "queue",
      occurrence = #queue, parameters = [#one, #one], type_arguments = [!bit]
    } : (!bit, !bit, !bit, !bit, !bit) -> (!bit, !bit, !bit, !bit)
    "ac.yield"(%queue#0, %queue#1, %queue#2, %queue#3) : (!bit, !bit, !bit, !bit) -> ()
  }) {sym_name = "queues.fixture.Fifo", source_owner = #owner, parameters = [], type_parameters = [],
      function_type = (!bit, !bit, !bit, !bit, !bit) -> (!bit, !bit, !bit, !bit),
      input_names = ["in_valid", "in_data", "out_ready", "pyc_clk", "pyc_rst"],
      output_names = ["ready", "valid", "data", "local_capacity"]} : () -> ()
  "ac.module"() ({
  ^bb0(%valid: !lanes, %data: !lanes, %take: !lanes, %clock: !lanes, %reset: !lanes):
    %result:4 = "ac.collection"(%valid, %data, %take, %clock, %reset) {
      callee = @queues.fixture.Fifo, instance_name = "lanes",
      occurrence = #family, shape = [#five], parameters = [], type_arguments = []
    } : (!lanes, !lanes, !lanes, !lanes, !lanes) -> (!lanes, !lanes, !lanes, !lanes)
    "ac.yield"(%result#0, %result#1, %result#2, %result#3) : (!lanes, !lanes, !lanes, !lanes) -> ()
  }) {sym_name = "queues.fixture.Family", source_owner = #owner, parameters = [], type_parameters = [],
      function_type = (!lanes, !lanes, !lanes, !lanes, !lanes) -> (!lanes, !lanes, !lanes, !lanes),
      input_names = ["valids", "payloads", "takes", "clocks", "resets"],
      output_names = ["ready", "valid", "data", "local_capacity"]} : () -> ()
  "ac.system"() {domain = "default", entry = {callee = @queues.fixture.Family, parameters = [], type_arguments = []}} : () -> ()
}
