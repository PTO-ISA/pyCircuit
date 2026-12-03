#w0 = #ac.static_expr<{kind = "literal", value = {kind = "integer", value = #ac.math_int<0>}, origin = {site = {definition = @Loops, ast_path = []}, expansion = []}, location = {path = "loops.py", line = 1 : i64, column = 1 : i64, end_line = 1 : i64, end_column = 1 : i64}}>
#w1 = #ac.static_expr<{kind = "literal", value = {kind = "integer", value = #ac.math_int<1>}, origin = {site = {definition = @Loops, ast_path = []}, expansion = []}, location = {path = "loops.py", line = 1 : i64, column = 1 : i64, end_line = 1 : i64, end_column = 1 : i64}}>
#w3 = #ac.static_expr<{kind = "literal", value = {kind = "integer", value = #ac.math_int<3>}, origin = {site = {definition = @Loops, ast_path = []}, expansion = []}, location = {path = "loops.py", line = 1 : i64, column = 1 : i64, end_line = 1 : i64, end_column = 1 : i64}}>
#w8 = #ac.static_expr<{kind = "literal", value = {kind = "integer", value = #ac.math_int<8>}, origin = {site = {definition = @Loops, ast_path = []}, expansion = []}, location = {path = "loops.py", line = 1 : i64, column = 1 : i64, end_line = 1 : i64, end_column = 1 : i64}}>
!b1 = !ac.bits<#w1>
!b3 = !ac.bits<#w3>
!b8 = !ac.bits<#w8>
!LoopsResult = !ac.struct<"LoopsResult">
module attributes {gfir.contract = 1 : i64, gfir.profile = "pycircuit-v1"} {
  ac.struct "LoopsResult" fields [{name = "before", type = !b8}, {name = "after", type = !b8}, {name = "a", type = !b8}, {name = "b", type = !b8}, {name = "flags", type = !b3}, {name = "natural", type = !b1}, {name = "zero_a", type = !b8}, {name = "zero_natural", type = !b1}]
  gfir.module @Loops(%x: !b8, %y: !b8, %stops: !b3) -> (!LoopsResult)
      attributes {source_owner = {package = "", path = "loops.py"}, input_names = ["x", "y", "stops"], output_names = ["result"], domains = ["default"]} {
    %initial = "ac.bits.constant4"() {pattern = "00000010"} : () -> !b8
    %s = gfir.var @s init %initial : !b8
    gfir.rule @update(%x0 = %x : !b8, %y0 = %y : !b8, %mask = %stops : !b3,
                  %s = %s : !ac.state<!b8>) -> (!LoopsResult) {
      %one = "ac.bits.constant4"() {pattern = "00000001"} : () -> !b8
      %shift = "ac.bits.constant4"() {pattern = "001"} : () -> !b3
      %zero8 = "ac.bits.constant4"() {pattern = "00000000"} : () -> !b8
      %before = gfir.read %s : (!ac.state<!b8>) -> !b8
      %a, %b, %flags, %natural = gfir.loop range 3 init(%x0, %y0, %mask) : (!b8, !b8, !b3) -> (!b8, !b8, !b3, !b1) {
      ^bb0(%ordinal: i64, %left: !b8, %right: !b8, %carry: !b3):
        %i = gfir.ordinal_bits %ordinal : i64 -> !b8
        %offset = "ac.bits.binary"(%i, %one) {opcode = "add"} : (!b8, !b8) -> !b8
        %next = "ac.bits.binary"(%right, %offset) {opcode = "add"} : (!b8, !b8) -> !b8
        %current = gfir.read %s : (!ac.state<!b8>) -> !b8
        %sum = "ac.bits.binary"(%current, %next) {opcode = "add"} : (!b8, !b8) -> !b8
        gfir.write %s, %sum : (!ac.state<!b8>, !b8) -> ()
        %next_flags = "ac.bits.binary"(%carry, %shift) {opcode = "lshr"} : (!b3, !b3) -> !b3
        %stop = "ac.bits.extract"(%carry) {low = #w0} : (!b3) -> !b1
        gfir.step (%next, %left, %next_flags) : (!b8, !b8, !b3) break_if %stop : !b1
      }
      %za, %zb, %zero_natural = gfir.loop range 0 init(%a, %b) : (!b8, !b8) -> (!b8, !b8, !b1) {
      ^bb0(%unused: i64, %left: !b8, %right: !b8):
        gfir.write %s, %zero8 : (!ac.state<!b8>, !b8) -> ()
        gfir.step (%zero8, %zero8) : (!b8, !b8)
      }
      %after = gfir.read %s : (!ac.state<!b8>) -> !b8
      %result = ac.struct.create(%before, %after, %a, %b, %flags, %natural, %za, %zero_natural) : (!b8, !b8, !b8, !b8, !b3, !b1, !b8, !b1) -> !LoopsResult
      gfir.yield %result : !LoopsResult
    }
    %result = gfir.result @update[0] : !LoopsResult
    gfir.yield %result : !LoopsResult
  }
  gfir.root @Loops kind "module" {domains = [{name = "default", edge = "rising", clock = {generated = "pyc_clk"}, reset = {generated = "pyc_rst"}}]}
}
