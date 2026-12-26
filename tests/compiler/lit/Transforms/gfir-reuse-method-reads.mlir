// RUN: %pycircuit_opt %s --gfir-reuse-reads --gfir-verify | %FileCheck %s

!bit = !ac.bits<1>
!byte = !ac.bits<8>
!word = !ac.bits<64>

module attributes {ac.source_units = [{package = "", path = "reads.py"}], gfir.contract = 1 : i64,
                   gfir.hierarchy = 1 : i64, gfir.profile = "pycircuit-v1"} {
  gfir.module @reads.Counter() -> ()
      attributes {source_owner = {package = "", path = "reads.py"}, input_names = [], output_names = [], domains = ["default"]} {
    %zero = "ac.bits.constant"() <{value = #ac.math_int<0>}> : () -> !byte
    gfir.var @count init %zero : !byte
    gfir.var @flag init %zero : !byte
    gfir.method @read() -> (!byte) {
      %value = gfir.read @count : !byte
      gfir.yield %value : !byte
    }
    gfir.method @sample(%offset: !byte) -> (!byte, !byte) {
      %value = gfir.call self["read"]() : () -> !byte
      %sum = "ac.bits.binary"(%value, %offset) <{opcode = "add"}> : (!byte, !byte) -> !byte
      gfir.yield %value, %sum : !byte, !byte
    }
    gfir.method @set(%next: !byte) -> () {
      gfir.write @count, %next : !byte
      gfir.yield
    }
    gfir.method @touch(%next: !byte) -> () {
      gfir.write @flag, %next : !byte
      gfir.yield
    }
    gfir.method @copy(%out: !byte, %value: !byte) -> () attributes {writable = {out = 0 : i64}} {
      gfir.write @out, %value : !byte
      gfir.yield
    }
    gfir.method @checked(%ok: !bit) -> (!byte) {
      gfir.guard %ok : !bit
      %value = gfir.read @count : !byte
      gfir.yield %value : !byte
    }
    gfir.yield
  }

  gfir.module @reads.Relay() -> ()
      attributes {source_owner = {package = "", path = "reads.py"}, input_names = [], output_names = [], domains = ["default"],
                  ref_formals = [{name = "other", target = @reads.Counter}]} {
    gfir.method @peek() -> (!byte) {
      %value = gfir.call ref(@other)["read"]() : () -> !byte
      gfir.yield %value : !byte
    }
    gfir.yield
  }

  gfir.module @reads.Top(%a: !byte, %b: !byte, %enable: !bit) -> (!word, !byte, !byte)
      attributes {source_owner = {package = "", path = "reads.py"}, input_names = ["a", "b", "enable"], output_names = ["samples", "before", "again"], domains = ["default"]} {
    %init = "ac.bits.constant"() <{value = #ac.math_int<0>}> : () -> !byte
    gfir.var @local init %init : !byte
    // CHECK: %[[SNAP:[0-9]+]] = gfir.read @local
    %before = gfir.read @local : !byte
    gfir.instance @left of @reads.Counter
    gfir.call @left() : () -> ()
    gfir.instance @right of @reads.Counter
    gfir.call @right() : () -> ()
    gfir.instance @relay of @reads.Relay {ref_actuals = [{formal = "other", kind = "local_instance", symbol = @left}]}
    gfir.call @relay() : () -> ()

    // Both results are reusable for the same receiver, arguments and state
    // version. The nested read sees set's candidate. Guards affect admission.
    // CHECK-LABEL: gfir.rule @inspect
    // CHECK: %[[OLD:[0-9]+]] = gfir.read @local
    // CHECK-NEXT: gfir.call @right["copy"](%[[OLD]]) bindings(0 = @local)
    // CHECK-NEXT: %[[UPDATED:[0-9]+]] = gfir.read @local
    // CHECK-NEXT: %[[FIRST:[0-9]+]]:2 = gfir.call @left["sample"]
    // CHECK-NEXT: gfir.call @left["touch"](%[[UPDATED]])
    // CHECK-NEXT: %[[OTHER:[0-9]+]]:2 = gfir.call @left["sample"]
    // CHECK-NEXT: %[[RIGHT:[0-9]+]]:2 = gfir.call @right["sample"]
    // CHECK-NEXT: %[[PEEK:[0-9]+]] = gfir.call @relay["peek"]
    // CHECK-NEXT: %[[SUM:[0-9]+]] = "ac.bits.binary"(%[[PEEK]], %[[PEEK]])
    // CHECK-NEXT: gfir.call @left["set"](%[[SUM]])
    // CHECK-NEXT: %[[FRESH:[0-9]+]] = gfir.call @relay["peek"]
    // CHECK-NEXT: %[[NEW:[0-9]+]]:2 = gfir.call @left["sample"]
    // CHECK-NEXT: %[[BOTH:[0-9]+]] = "ac.bits.binary"(%[[FRESH]], %[[NEW]]#0)
    // CHECK-NEXT: %[[G1:[0-9]+]] = gfir.call @left["checked"]
    // CHECK-NEXT: %[[G2:[0-9]+]] = gfir.call @left["checked"]
    // CHECK-NEXT: "ac.bits.concat"(%[[FIRST]]#1, %[[FIRST]]#0, %[[FIRST]]#1, %[[OTHER]]#1, %[[RIGHT]]#1, %[[BOTH]], %[[G1]], %[[G2]])
    gfir.rule @inspect(%x = %a : !byte, %y = %b : !byte, %go = %enable : !bit) -> (!word) {
      %old = gfir.read @local : !byte
      gfir.call @right["copy"](%old) bindings(0 = @local) : (!byte, !byte) -> ()
      %updated = gfir.read @local : !byte
      %first:2 = gfir.call @left["sample"](%x) : (!byte) -> (!byte, !byte)
      gfir.call @left["touch"](%updated) : (!byte) -> ()
      %same:2 = gfir.call @left["sample"](%x) : (!byte) -> (!byte, !byte)
      %other:2 = gfir.call @left["sample"](%y) : (!byte) -> (!byte, !byte)
      %right:2 = gfir.call @right["sample"](%y) : (!byte) -> (!byte, !byte)
      // A write through @left invalidates the read through the reference.
      %p = gfir.call @relay["peek"]() : () -> !byte
      %q = gfir.call @relay["peek"]() : () -> !byte
      %sum = "ac.bits.binary"(%p, %q) <{opcode = "add"}> : (!byte, !byte) -> !byte
      gfir.call @left["set"](%sum) : (!byte) -> ()
      %r = gfir.call @relay["peek"]() : () -> !byte
      %after:2 = gfir.call @left["sample"](%x) : (!byte) -> (!byte, !byte)
      %both = "ac.bits.binary"(%r, %after#0) <{opcode = "add"}> : (!byte, !byte) -> !byte
      %g1 = gfir.call @left["checked"](%go) : (!bit) -> !byte
      %g2 = gfir.call @left["checked"](%go) : (!bit) -> !byte
      %packed = "ac.bits.concat"(%first#1, %same#0, %same#1, %other#1, %right#1, %both, %g1, %g2)
          : (!byte, !byte, !byte, !byte, !byte, !byte, !byte, !byte) -> !word
      gfir.yield %packed : !word
    }
    %samples = gfir.result @inspect[0] : !word
    // Graph reads always see the same snapshot, including after the Rule.
    // CHECK-NOT: gfir.read @local
    // CHECK: gfir.yield %{{[0-9]+}}, %[[SNAP]], %[[SNAP]]
    %again = gfir.read @local : !byte
    gfir.yield %samples, %before, %again : !word, !byte, !byte
  }
  gfir.root @reads.Top kind "module" {domains = [{clock = {generated = "pyc_clk"}, edge = "rising", name = "default", reset = {generated = "pyc_rst"}}], execution_policy = {reset = "strict"}}
}
