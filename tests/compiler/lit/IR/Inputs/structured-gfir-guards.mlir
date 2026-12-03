#w1 = #ac.static_expr<{kind = "literal", value = {kind = "integer", value = #ac.math_int<1>}, origin = {site = {definition = @Top, ast_path = []}, expansion = []}, location = {path = "guard.py", line = 1 : i64, column = 1 : i64, end_line = 1 : i64, end_column = 2 : i64}}>
!b1 = !ac.bits<#w1>
#w8 = #ac.static_expr<{kind = "literal", value = {kind = "integer", value = #ac.math_int<8>}, origin = {site = {definition = @Top, ast_path = []}, expansion = []}, location = {path = "guard.py", line = 1 : i64, column = 1 : i64, end_line = 1 : i64, end_column = 2 : i64}}>
!b8 = !ac.bits<#w8>
#advance_registration = {site = {definition = @advance, ast_path = [{kind = "index", value = 1 : i64}]}, expansion = []}
#advance_check = {site = {definition = @advance, ast_path = [{kind = "index", value = 2 : i64}]}, expansion = []}
#advance_span = {path = "guard.py", line = 12 : i64, column = 5 : i64, end_line = 12 : i64, end_column = 22 : i64}
#advance_check_id = {registration = #advance_registration, check = #advance_check, obligation = 0 : i64}
#increment_registration = {site = {definition = @increment, ast_path = [{kind = "index", value = 5 : i64}]}, expansion = []}
#increment_site = {site = {definition = @increment, ast_path = [{kind = "index", value = 6 : i64}]}, expansion = []}
#increment_observation = {invocation = [], ordinal = 0 : i64, owner = "root/child", registration = #increment_registration, site = #increment_site}
#increment_span = {path = "guard.py", line = 15 : i64, column = 5 : i64, end_line = 15 : i64, end_column = 26 : i64}
#increment_spec = {event = "value", items = [{kind = "value", ordinal = 0 : i64}], level = "info"}
module attributes {gfir.contract = 1 : i64, gfir.profile = "pycircuit-v1"} {
  gfir.module @Child(%a: !b1, %b: !b1, %select: !b1) -> (!b8)
      attributes {source_owner = {package = "", path = "guard.py"}, input_names = ["a", "b", "select"], output_names = ["value"], domains = ["default"]} {
    %zero = "ac.bits.constant4"() {pattern = "00000000"} : () -> !b8
    %value = gfir.var @value init %zero : !b8
    gfir.method @inspect() [%value = %value : !ac.state<!b8>] -> (!b8) {
      %old = gfir.read %value : (!ac.state<!b8>) -> !b8
      gfir.yield %old : !b8
    }
    gfir.method @increment() [%value = %value : !ac.state<!b8>] -> () {
      %one = "ac.bits.constant4"() {pattern = "00000001"} : () -> !b8
      %old = gfir.call self["inspect"]() : () -> (!b8)
      gfir.effect log (%old) {observation_id = #increment_observation, location = #increment_span, spec = #increment_spec} : (!b8)
      %next = "ac.bits.binary"(%old, %one) {opcode = "add"} : (!b8, !b8) -> !b8
      gfir.write %value, %next : (!ac.state<!b8>, !b8) -> ()
      gfir.yield
    }
    gfir.method @advance_twice(%enabled: !b1) [%value = %value : !ac.state<!b8>] -> () {
      gfir.if %enabled : !b1 -> () {
        gfir.call self["increment"]() : () -> ()
        gfir.call self["increment"]() : () -> ()
        gfir.yield
      } else { gfir.yield }
      gfir.yield
    }
    gfir.rule @advance(%first = %a : !b1, %second = %b : !b1, %selector = %select : !b1) -> () {
      gfir.guard %first : !b1
      gfir.effect assert %first {check_id = #advance_check_id, location = #advance_span, message = "guard: first"} : !b1
      gfir.guard %second : !b1
      gfir.if %selector : !b1 -> () {
        gfir.call self["advance_twice"](%second) : (!b1) -> ()
        gfir.yield
      } else {
        %unused = gfir.call self["inspect"]() : () -> (!b8)
        gfir.yield
      }
      gfir.yield
    }
    %out = gfir.read %value : (!ac.state<!b8>) -> !b8
    gfir.yield %out : !b8
  }
  gfir.module @Top(%a: !b1, %b: !b1, %select: !b1) -> (!b8, !b8)
      attributes {source_owner = {package = "", path = "guard.py"}, input_names = ["a", "b", "select"], output_names = ["value", "sibling"], domains = ["default"]} {
    %zero = "ac.bits.constant4"() {pattern = "00000000"} : () -> !b8
    %sibling = gfir.var @sibling init %zero : !b8
    gfir.rule @independent(%sibling = %sibling : !ac.state<!b8>) -> () {
      %old = gfir.read %sibling : (!ac.state<!b8>) -> !b8
      %one = "ac.bits.constant4"() {pattern = "00000001"} : () -> !b8
      %next = "ac.bits.binary"(%old, %one) {opcode = "add"} : (!b8, !b8) -> !b8
      gfir.write %sibling, %next : (!ac.state<!b8>, !b8) -> ()
      gfir.yield
    }
    %child = gfir.instance @child of @Child()
    %value = gfir.call %child(%a, %b, %select) : (!ac.module_ref<@Child>, !b1, !b1, !b1) -> (!b8)
    %out = gfir.read %sibling : (!ac.state<!b8>) -> !b8
    gfir.yield %value, %out : !b8, !b8
  }
  gfir.root @Top kind "module" {domains = [{name = "default", edge = "rising", clock = {generated = "pyc_clk"}, reset = {generated = "pyc_rst"}}]}
}
