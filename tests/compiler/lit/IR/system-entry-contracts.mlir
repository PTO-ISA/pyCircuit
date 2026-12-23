// RUN: %pycircuit_opt %s --split-input-file --ac-verify-hardware --verify-diagnostics
// The final-stage system entry (`ac.system`) is the root of every linked
// package. Its shape checks were pinned at base by
// tests/system/test_source_system_execution.py (root_kind) and nothing pins
// them now.

// A passthrough leaf selected by a default-domain system entry is the control.
!b1 = !ac.bits<1>
module {
  "ac.module"() ({
  ^bb0(%a: !b1):
    "ac.yield"(%a) : (!b1) -> ()
  }) {sym_name = "top", source_owner = {package = "", path = "top.py"}, parameters = [], type_parameters = [], function_type = (!b1) -> !b1, input_names = ["a"], output_names = ["q"]} : () -> ()
  "ac.system"() {entry = {callee = @top, parameters = [], type_arguments = []}, domain = "default"} : () -> ()
}

// -----
!b1 = !ac.bits<1>
module {
  // expected-error@+1 {{'ac.module' op ac.root_kind must be 'system' when present}}
  "ac.module"() ({
  ^bb0(%a: !b1):
    "ac.yield"(%a) : (!b1) -> ()
  }) {sym_name = "top", ac.root_kind = "module", source_owner = {package = "", path = "top.py"}, parameters = [], type_parameters = [], function_type = (!b1) -> !b1, input_names = ["a"], output_names = ["q"]} : () -> ()
  "ac.system"() {entry = {callee = @top, parameters = [], type_arguments = []}, domain = "default"} : () -> ()
}

// -----
!b1 = !ac.bits<1>
module {
  "ac.module"() ({
  ^bb0(%a: !b1):
    "ac.yield"(%a) : (!b1) -> ()
  }) {sym_name = "top", source_owner = {package = "", path = "top.py"}, parameters = [], type_parameters = [], function_type = (!b1) -> !b1, input_names = ["a"], output_names = ["q"]} : () -> ()
  // expected-error@+1 {{'ac.system' op system requires package placement and default domain}}
  "ac.system"() {entry = {callee = @top, parameters = [], type_arguments = []}, domain = "sampled"} : () -> ()
}

// -----
!b1 = !ac.bits<1>
module {
  "ac.module"() ({
  ^bb0(%a: !b1):
    "ac.yield"(%a) : (!b1) -> ()
  }) {sym_name = "top", source_owner = {package = "", path = "top.py"}, parameters = [], type_parameters = [], function_type = (!b1) -> !b1, input_names = ["a"], output_names = ["q"]} : () -> ()
  // expected-error@+1 {{'ac.system' op system entry requires callee, parameters and type_arguments}}
  "ac.system"() {entry = {callee = @top, parameters = []}, domain = "default"} : () -> ()
}

// -----
!b1 = !ac.bits<1>
module {
  "ac.module"() ({
  ^bb0(%a: !b1):
    "ac.yield"(%a) : (!b1) -> ()
  }) {sym_name = "top", source_owner = {package = "", path = "top.py"}, parameters = [], type_parameters = [], function_type = (!b1) -> !b1, input_names = ["a"], output_names = ["q"]} : () -> ()
  // expected-error@+1 {{'ac.system' op root integer arguments require StaticExpr}}
  "ac.system"() {entry = {callee = @top, parameters = ["one"], type_arguments = []}, domain = "default"} : () -> ()
}

// -----
!b1 = !ac.bits<1>
module {
  "ac.module"() ({
  ^bb0(%a: !b1):
    "ac.yield"(%a) : (!b1) -> ()
  }) {sym_name = "top", source_owner = {package = "", path = "top.py"}, parameters = [], type_parameters = [], function_type = (!b1) -> !b1, input_names = ["a"], output_names = ["q"]} : () -> ()
  // expected-error@+1 {{'ac.system' op root type arguments require finite hardware payload}}
  "ac.system"() {entry = {callee = @top, parameters = [], type_arguments = ["i64"]}, domain = "default"} : () -> ()
}
