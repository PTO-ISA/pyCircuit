// RUN: %pycircuit_opt %s --split-input-file --verify-diagnostics

// State declarations belong to the graph of their owning Module.
module {
  %zero = "ac.bits.constant"() <{value = #ac.math_int<0>}> : () -> !ac.bits<8>
  // expected-error @+1 {{requires direct ac.source.module placement}}
  %state = ac.source.state @count init %zero : !ac.bits<8>
}

// -----

// Guards may use a read snapshot but may not stage a state write.
!bit = !ac.bits<1>
!byte = !ac.bits<8>
!state = !ac.state<!byte>
module attributes {ac.source_owner = {package = "effects", path = "transaction.py"}, ac.source.unit_kind = "implementation", ac.source.stage = "source"} {
  ac.source.module @effects.transaction.Counter() -> ()
      attributes {input_names = [], output_names = [], domains = ["default"]} {
    %zero = "ac.bits.constant"() <{value = #ac.math_int<0>}> : () -> !byte
    %count = ac.source.state @count init %zero : !byte
    ac.source.method @add(%value: !byte, %enabled: !bit) [%state = %count : !state] guard {
      // expected-error @+1 {{state stores are forbidden in guards}}
      ac.source.store %state, %value : (!state, !byte) -> ()
      ac.source.yield %enabled : !bit
    } -> (!byte) {
      %old = ac.source.load %state : (!state) -> !byte
      ac.source.store %state, %value : (!state, !byte) -> ()
      ac.source.yield %old : !byte
    }
    ac.source.yield
  }
}

// -----

// A Method body must yield its declared hardware result type.
!bit = !ac.bits<1>
!byte = !ac.bits<8>
!state = !ac.state<!byte>
module attributes {ac.source_owner = {package = "effects", path = "transaction.py"}, ac.source.unit_kind = "implementation", ac.source.stage = "source"} {
  ac.source.module @effects.transaction.Counter() -> ()
      attributes {input_names = [], output_names = [], domains = ["default"]} {
    %zero = "ac.bits.constant"() <{value = #ac.math_int<0>}> : () -> !byte
    %count = ac.source.state @count init %zero : !byte
    ac.source.method @add(%value: !byte, %enabled: !bit) [%state = %count : !state] -> (!byte) {
      ac.source.store %state, %value : (!state, !byte) -> ()
      // expected-error @+1 {{values must match the function results}}
      ac.source.yield %enabled : !bit
    }
    ac.source.yield
  }
}
