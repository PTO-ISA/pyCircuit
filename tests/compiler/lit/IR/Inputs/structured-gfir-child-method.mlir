#w1 = #ac.static_expr<{kind = "literal", value = {kind = "integer", value = #ac.math_int<1>}, origin = {site = {definition = @Parent, ast_path = []}, expansion = []}, location = {path = "parent.py", line = 1 : i64, column = 1 : i64, end_line = 1 : i64, end_column = 2 : i64}}>
!b1 = !ac.bits<#w1>
#w8 = #ac.static_expr<{kind = "literal", value = {kind = "integer", value = #ac.math_int<8>}, origin = {site = {definition = @Parent, ast_path = []}, expansion = []}, location = {path = "parent.py", line = 1 : i64, column = 1 : i64, end_line = 1 : i64, end_column = 2 : i64}}>
!b8 = !ac.bits<#w8>
!AccumulatorRef = !ac.module_ref<@Accumulator>
!WriterRef = !ac.module_ref<@Writer>
module attributes {gfir.contract = 1 : i64, gfir.profile = "pycircuit-v1"} {
  gfir.module @Accumulator() -> (!b8)
      attributes {source_owner = {package = "", path = "accumulator.py"},
                  input_names = [], output_names = ["total"], domains = ["default"]} {
    %zero = "ac.bits.constant4"() {pattern = "00000000"} : () -> !b8
    %total = gfir.var @total init %zero : !b8
    gfir.method @add(%delta: !b8) [%total = %total : !ac.state<!b8>] -> (!b8) {
      %old = gfir.read %total : (!ac.state<!b8>) -> !b8
      %next = "ac.bits.binary"(%old, %delta) {opcode = "add"} : (!b8, !b8) -> !b8
      gfir.write %total, %next : (!ac.state<!b8>, !b8) -> ()
      gfir.yield %next : !b8
    }
    gfir.method @snapshot() [%total = %total : !ac.state<!b8>] -> (!b8) {
      %old = gfir.read %total : (!ac.state<!b8>) -> !b8
      gfir.yield %old : !b8
    }
    gfir.method @add_and_read(%delta: !b8) [%total = %total : !ac.state<!b8>] -> (!b8) {
      %sum = gfir.call self["add"](%delta) : (!b8) -> (!b8)
      %candidate = gfir.call self["snapshot"]() : () -> (!b8)
      gfir.yield %candidate : !b8
    }
    %old = gfir.read %total : (!ac.state<!b8>) -> !b8
    gfir.yield %old : !b8
  }

  gfir.module @Writer(%counter: !AccumulatorRef) -> (!b8)
      attributes {source_owner = {package = "", path = "writer.py"},
                  input_names = ["counter"], output_names = ["stepped"], domains = ["default"]} {
    gfir.rule @write(%counter = %counter : !AccumulatorRef) -> (!b8) {
      %three = "ac.bits.constant4"() {pattern = "00000011"} : () -> !b8
      %stepped = gfir.call %counter["add_and_read"](%three) : (!AccumulatorRef, !b8) -> (!b8)
      gfir.yield %stepped : !b8
    }
    %stepped = gfir.result @write[0] : !b8
    gfir.yield %stepped : !b8
  }

  gfir.module @Parent(%allow: !b1) -> (!b8, !b8, !b8, !b8, !b8)
      attributes {source_owner = {package = "", path = "parent.py"},
                  input_names = ["allow"], output_names = ["q", "first", "second", "observed", "from_writer"], domains = ["default"]} {
    %child = gfir.instance @child of @Accumulator()
    %other = gfir.instance @other of @Accumulator()
    %idle = gfir.instance @idle of @Accumulator()
    %writer = gfir.instance @writer of @Writer(%child : !AccumulatorRef) {domains = {default = "default"}}
    %q_b = gfir.call %other() : (!AccumulatorRef) -> (!b8)
    %untouched = gfir.call %idle() : (!AccumulatorRef) -> (!b8)
    %q = gfir.call %child() : (!AccumulatorRef) -> (!b8)
    %from_writer = gfir.call %writer() : (!WriterRef) -> (!b8)
    gfir.rule @writer_rule(%enabled = %allow : !b1, %child = %child : !AccumulatorRef) -> (!b8, !b8) {
      %three = "ac.bits.constant4"() {pattern = "00000011"} : () -> !b8
      %five = "ac.bits.constant4"() {pattern = "00000101"} : () -> !b8
      %first = gfir.call %child["add_and_read"](%three) : (!AccumulatorRef, !b8) -> (!b8)
      %second = gfir.call %child["add"](%five) : (!AccumulatorRef, !b8) -> (!b8)
      gfir.guard %enabled : !b1
      gfir.yield %first, %second : !b8, !b8
    }
    gfir.rule @inspect(%child = %child : !AccumulatorRef) -> (!b8) {
      %old = gfir.call %child["snapshot"]() : (!AccumulatorRef) -> (!b8)
      gfir.yield %old : !b8
    }
    %first = gfir.result @writer_rule[0] : !b8
    %second = gfir.result @writer_rule[1] : !b8
    %observed = gfir.result @inspect[0] : !b8
    gfir.yield %q, %first, %second, %observed, %from_writer : !b8, !b8, !b8, !b8, !b8
  }
  gfir.root @Parent kind "module" {domains = [{name = "default", edge = "rising", clock = {generated = "pyc_clk"}, reset = {generated = "pyc_rst"}}]}
}
