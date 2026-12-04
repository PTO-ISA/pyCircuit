// RUN: %pycircuit_opt %s --split-input-file --verify-diagnostics | %FileCheck %s

#w65 = #ac.static_expr<{kind = "literal", value = {kind = "integer", value = #ac.math_int<65>}}>
!b65 = !ac.bits<#w65>

func.func @native_and_expression() -> (!b65, !b65) {
  // CHECK: "ac.bits.constant"() <{value = #ac.math_int<18446744073709551616>}>
  %native = "ac.bits.constant"() <{value = #ac.math_int<18446744073709551616>}> : () -> !b65
  // CHECK: "ac.bits.constant"() <{value = #ac.static_expr<
  %expression = "ac.bits.constant"() <{value = #ac.static_expr<{kind = "literal", value = {kind = "integer", value = #ac.math_int<7>}}>}> : () -> !b65
  return %native, %expression : !b65, !b65
}

// -----

#w2 = #ac.static_expr<{kind = "literal", value = {kind = "integer", value = #ac.math_int<2>}}>
!b2 = !ac.bits<#w2>

func.func @too_wide() -> !b2 {
  // expected-error @+1 {{bits constant does not fit its result width}}
  %native = "ac.bits.constant"() <{value = #ac.math_int<4>}> : () -> !b2
  return %native : !b2
}

// -----

#w2 = #ac.static_expr<{kind = "literal", value = {kind = "integer", value = #ac.math_int<2>}}>
!b2 = !ac.bits<#w2>

func.func @negative() -> !b2 {
  // expected-error @+1 {{bits constant must be nonnegative}}
  %native = "ac.bits.constant"() <{value = #ac.math_int<-1>}> : () -> !b2
  return %native : !b2
}
