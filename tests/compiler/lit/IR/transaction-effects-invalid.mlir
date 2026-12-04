// RUN: %pycircuit_opt %s --split-input-file --verify-diagnostics

// State declarations belong to the graph of their owning Module.
module {
  %zero = "ac.bits.constant"() <{value = #ac.math_int<0>}> : () -> !ac.bits<8>
  // expected-error @+1 {{requires direct sac.module placement}}
  %state = sac.state @count init %zero : !ac.bits<8>
}

// -----

// Guards may use a read snapshot but may not stage a state write.
!bit = !ac.bits<1>
!byte = !ac.bits<8>
!state = !ac.state<!byte>
module attributes {ac.source_owner = {package = "effects", path = "transaction.py"}, sac.unit_kind = "implementation", sac.stage = "source"} {
  sac.module @effects.transaction.Counter() -> ()
      attributes {input_names = [], output_names = [], domains = ["default"]} {
    %zero = "ac.bits.constant"() <{value = #ac.math_int<0>}> : () -> !byte
    %count = sac.state @count init %zero : !byte
    sac.method @add(%value: !byte, %enabled: !bit) [%state = %count : !state] guard {
      // expected-error @+1 {{state stores are forbidden in guards}}
      sac.store %state, %value : (!state, !byte) -> ()
      sac.yield %enabled : !bit
    } -> (!byte) {
      %old = sac.load %state : (!state) -> !byte
      sac.store %state, %value : (!state, !byte) -> ()
      sac.yield %old : !byte
    }
    sac.yield
  }
}

// -----

// A Method body must yield its declared hardware result type.
!bit = !ac.bits<1>
!byte = !ac.bits<8>
!state = !ac.state<!byte>
module attributes {ac.source_owner = {package = "effects", path = "transaction.py"}, sac.unit_kind = "implementation", sac.stage = "source"} {
  sac.module @effects.transaction.Counter() -> ()
      attributes {input_names = [], output_names = [], domains = ["default"]} {
    %zero = "ac.bits.constant"() <{value = #ac.math_int<0>}> : () -> !byte
    %count = sac.state @count init %zero : !byte
    sac.method @add(%value: !byte, %enabled: !bit) [%state = %count : !state] -> (!byte) {
      sac.store %state, %value : (!state, !byte) -> ()
      // expected-error @+1 {{values must match the function results}}
      sac.yield %enabled : !bit
    }
    sac.yield
  }
}
