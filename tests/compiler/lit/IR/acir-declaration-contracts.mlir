// RUN: %pycircuit_opt %s --split-input-file --verify-diagnostics
// Structured (Source ACIR) resource and module declarations reject malformed geometry
// and port metadata. The queue depth/latency checks used to be pinned by the
// native QueueContractsTest of the retired chain; the rest of the Source ACIR
// verifiers had no direct negative test.

// A well-formed unit is the control.
!bit = !ac.bits<1>
!byte = !ac.bits<8>
module attributes {ac.source_owner = {package = "probe", path = "probe.py"}, ac.source.unit_kind = "implementation", ac.source.stage = "source"} {
  ac.source.module @probe.Queue() -> ()
      attributes {input_names = [], output_names = [], domains = ["default"]} {
    %queue = ac.source.queue @queue element !byte depth 2 latency 1 policy "local_occupancy"
    %memory = ac.source.memory @memory element !byte kind "sync_mem" depth 4
    ac.source.yield
  }
}

// ac.source.queue geometry

// -----
!byte = !ac.bits<8>
module attributes {ac.source_owner = {package = "probe", path = "probe.py"}, ac.source.unit_kind = "implementation", ac.source.stage = "source"} {
  ac.source.module @probe.Queue() -> ()
      attributes {input_names = [], output_names = [], domains = ["default"]} {
    // expected-error@+1 {{'ac.source.queue' op depth must be positive and fit u64}}
    %queue = ac.source.queue @queue element !byte depth 0 latency 1 policy "local_occupancy"
    ac.source.yield
  }
}

// -----
!byte = !ac.bits<8>
module attributes {ac.source_owner = {package = "probe", path = "probe.py"}, ac.source.unit_kind = "implementation", ac.source.stage = "source"} {
  ac.source.module @probe.Queue() -> ()
      attributes {input_names = [], output_names = [], domains = ["default"]} {
    // expected-error@+1 {{'ac.source.queue' op latency must be positive and fit u64}}
    %queue = ac.source.queue @queue element !byte depth 2 latency 0 policy "local_occupancy"
    ac.source.yield
  }
}

// -----
!byte = !ac.bits<8>
module attributes {ac.source_owner = {package = "probe", path = "probe.py"}, ac.source.unit_kind = "implementation", ac.source.stage = "source"} {
  ac.source.module @probe.Queue() -> ()
      attributes {input_names = [], output_names = [], domains = ["default"]} {
    // expected-error@+1 {{'ac.source.queue' op policy must be local_occupancy or downstream_pop}}
    %queue = ac.source.queue @queue element !byte depth 2 latency 1 policy "eager"
    ac.source.yield
  }
}

// -----
!bit = !ac.bits<1>
module attributes {ac.source_owner = {package = "probe", path = "probe.py"}, ac.source.unit_kind = "implementation", ac.source.stage = "source"} {
  ac.source.module @probe.Queue(%enable : !bit) -> ()
      attributes {input_names = ["enable"], output_names = [], domains = ["default"]} {
    // expected-error@+1 {{'ac.source.queue' op in_valid and in_data must be bound together}}
    %queue = ac.source.queue @queue element !bit depth 2 latency 1 policy "local_occupancy" in(%enable : !bit)
    ac.source.yield
  }
}

// -----
!bit = !ac.bits<1>
!byte = !ac.bits<8>
module attributes {ac.source_owner = {package = "probe", path = "probe.py"}, ac.source.unit_kind = "implementation", ac.source.stage = "source"} {
  ac.source.module @probe.Queue(%enable : !bit, %data : !byte) -> ()
      attributes {input_names = ["enable", "data"], output_names = [], domains = ["default"]} {
    // expected-error@+1 {{'ac.source.queue' op in_data must have the queue element type}}
    %queue = ac.source.queue @queue element !bit depth 2 latency 1 policy "local_occupancy" in(%enable : !bit, %data : !byte)
    ac.source.yield
  }
}

// -----
!byte = !ac.bits<8>
module attributes {ac.source_owner = {package = "probe", path = "probe.py"}, ac.source.unit_kind = "implementation", ac.source.stage = "source"} {
  ac.source.module @probe.Queue() -> ()
      attributes {input_names = [], output_names = [], domains = ["default"]} {
    // expected-error@+1 {{'ac.source.queue' op declaration name 'queue' must be unique within the module}}
    %queue = ac.source.queue @queue element !byte depth 2 latency 1 policy "local_occupancy"
    %again = ac.source.queue @queue element !byte depth 4 latency 1 policy "downstream_pop"
    ac.source.yield
  }
}

// ac.source.memory geometry

// -----
!byte = !ac.bits<8>
module attributes {ac.source_owner = {package = "probe", path = "probe.py"}, ac.source.unit_kind = "implementation", ac.source.stage = "source"} {
  ac.source.module @probe.Memory() -> ()
      attributes {input_names = [], output_names = [], domains = ["default"]} {
    // expected-error@+1 {{'ac.source.memory' op kind must be sync_mem, sync_mem_dp or byte_mem}}
    %memory = ac.source.memory @memory element !byte kind "dram" depth 4
    ac.source.yield
  }
}

// -----
!byte = !ac.bits<8>
module attributes {ac.source_owner = {package = "probe", path = "probe.py"}, ac.source.unit_kind = "implementation", ac.source.stage = "source"} {
  ac.source.module @probe.Memory() -> ()
      attributes {input_names = [], output_names = [], domains = ["default"]} {
    // expected-error@+1 {{'ac.source.memory' op explicit access must be raw}}
    %memory = ac.source.memory @memory element !byte kind "sync_mem" depth 4 {access = "checked"}
    ac.source.yield
  }
}

// -----
!byte = !ac.bits<8>
module attributes {ac.source_owner = {package = "probe", path = "probe.py"}, ac.source.unit_kind = "implementation", ac.source.stage = "source"} {
  ac.source.module @probe.Memory() -> ()
      attributes {input_names = [], output_names = [], domains = ["default"]} {
    // expected-error@+1 {{'ac.source.memory' op declaration name 'memory' must be unique within the module}}
    %memory = ac.source.memory @memory element !byte kind "sync_mem" depth 4
    %again = ac.source.memory @memory element !byte kind "byte_mem" depth 4
    ac.source.yield
  }
}

// ac.source.state declarations

// -----
!byte = !ac.bits<8>
module attributes {ac.source_owner = {package = "probe", path = "probe.py"}, ac.source.unit_kind = "implementation", ac.source.stage = "source"} {
  ac.source.module @probe.Cell() -> ()
      attributes {input_names = [], output_names = [], domains = ["default"]} {
    %initial = "ac.bits.constant"() <{value = #ac.math_int<0>}> : () -> !byte
    // expected-error@+1 {{'ac.source.state' op source_kind must be nominal or table}}
    %cell = ac.source.state @cell init %initial {source_kind = "register"} : !byte
    ac.source.yield
  }
}

// -----
!byte = !ac.bits<8>
module attributes {ac.source_owner = {package = "probe", path = "probe.py"}, ac.source.unit_kind = "implementation", ac.source.stage = "source"} {
  ac.source.module @probe.Cell() -> ()
      attributes {input_names = [], output_names = [], domains = ["default"]} {
    %initial = "ac.bits.constant"() <{value = #ac.math_int<0>}> : () -> !byte
    // expected-error@+1 {{'ac.source.state' op declaration name 'cell' must be unique within the module}}
    %cell = ac.source.state @cell init %initial : !byte
    %again = ac.source.state @cell init %initial : !byte
    ac.source.yield
  }
}

// ac.source.module port metadata

// -----
!bit = !ac.bits<1>
module attributes {ac.source_owner = {package = "probe", path = "probe.py"}, ac.source.unit_kind = "implementation", ac.source.stage = "source"} {
  // expected-error@+1 {{'ac.source.module' op port name counts must match the function signature}}
  ac.source.module @probe.Ports(%enable : !bit) -> ()
      attributes {input_names = [], output_names = [], domains = ["default"]} {
    ac.source.yield
  }
}

// -----
!bit = !ac.bits<1>
module attributes {ac.source_owner = {package = "probe", path = "probe.py"}, ac.source.unit_kind = "implementation", ac.source.stage = "source"} {
  // expected-error@+1 {{'ac.source.module' op the physical clock and reset ports do not exist on structured modules}}
  ac.source.module @probe.Ports(%clock : !bit) -> ()
      attributes {input_names = ["pyc_clk"], output_names = [], domains = ["default"]} {
    ac.source.yield
  }
}

// -----
!bit = !ac.bits<1>
module attributes {ac.source_owner = {package = "probe", path = "probe.py"}, ac.source.unit_kind = "implementation", ac.source.stage = "source"} {
  // expected-error@+1 {{'ac.source.module' op port names must be nonempty and unique}}
  ac.source.module @probe.Ports(%first : !bit, %second : !bit) -> ()
      attributes {input_names = ["same", "same"], output_names = [], domains = ["default"]} {
    ac.source.yield
  }
}

// -----
!bit = !ac.bits<1>
module attributes {ac.source_owner = {package = "probe", path = "probe.py"}, ac.source.unit_kind = "implementation", ac.source.stage = "source"} {
  // expected-error@+1 {{'ac.source.module' op domains must not be empty when present}}
  ac.source.module @probe.Ports(%enable : !bit) -> ()
      attributes {input_names = ["enable"], output_names = [], domains = []} {
    ac.source.yield
  }
}

// -----
!bit = !ac.bits<1>
module attributes {ac.source_owner = {package = "probe", path = "probe.py"}, ac.source.unit_kind = "implementation", ac.source.stage = "source"} {
  // expected-error@+1 {{'ac.source.module' op v1 admits at most one clock domain}}
  ac.source.module @probe.Ports(%enable : !bit) -> ()
      attributes {input_names = ["enable"], output_names = [], domains = ["default", "sampled"]} {
    ac.source.yield
  }
}

// -----
module attributes {ac.source_owner = {package = "probe", path = "probe.py"}, ac.source.unit_kind = "implementation", ac.source.stage = "source"} {
  // expected-error@+1 {{'ac.source.module' op root_kind must be module or system}}
  ac.source.module @probe.Root() -> ()
      attributes {input_names = [], output_names = [], domains = ["default"], root_kind = "component"} {
    ac.source.yield
  }
}

// -----
!bit = !ac.bits<1>
module attributes {ac.source_owner = {package = "probe", path = "probe.py"}, ac.source.unit_kind = "implementation", ac.source.stage = "source"} {
  // expected-error@+1 {{'ac.source.module' op a system definition takes no inputs, outputs or parameters}}
  ac.source.module @probe.Root(%enable : !bit) -> ()
      attributes {input_names = ["enable"], output_names = [], domains = ["default"], root_kind = "system"} {
    ac.source.yield
  }
}
