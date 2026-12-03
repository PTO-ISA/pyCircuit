#w1 = #ac.static_expr<{kind = "literal", value = {kind = "integer", value = #ac.math_int<1>}, origin = {site = {definition = @Decode, ast_path = []}, expansion = []}, location = {path = "switch.py", line = 1 : i64, column = 1 : i64, end_line = 1 : i64, end_column = 2 : i64}}>
#w3 = #ac.static_expr<{kind = "literal", value = {kind = "integer", value = #ac.math_int<3>}, origin = {site = {definition = @Decode, ast_path = []}, expansion = []}, location = {path = "switch.py", line = 1 : i64, column = 1 : i64, end_line = 1 : i64, end_column = 2 : i64}}>
#w8 = #ac.static_expr<{kind = "literal", value = {kind = "integer", value = #ac.math_int<8>}, origin = {site = {definition = @Decode, ast_path = []}, expansion = []}, location = {path = "switch.py", line = 1 : i64, column = 1 : i64, end_line = 1 : i64, end_column = 2 : i64}}>
!b1 = !ac.bits<#w1>
!b3 = !ac.bits<#w3>
!b8 = !ac.bits<#w8>
!SwitchResult = !ac.struct<"SwitchResult">
module attributes {gfir.contract = 1 : i64, gfir.profile = "pycircuit-v1"} {
  ac.struct "SwitchResult" fields [{name = "decoded", type = !b8}, {name = "accepted", type = !b1}, {name = "committed", type = !b8}]
  gfir.module @Decode(%opcode: !b3, %enable: !b1) -> (!SwitchResult)
      attributes {source_owner = {package = "", path = "switch.py"},
                  input_names = ["opcode", "enable"], output_names = ["result"], domains = ["default"]} {
    %zero8 = "ac.bits.constant4"() {pattern = "00000000"} : () -> !b8
    %seen = gfir.var @seen init %zero8 : !b8
    gfir.rule @decode(%op = %opcode : !b3, %en = %enable : !b1,
                  %seen = %seen : !ac.state<!b8>, %zero8 = %zero8 : !b8) -> (!SwitchResult) {
      %decoded = gfir.switch %op : !b3 -> (!b8)
          case [0] {
            %add = "ac.bits.constant4"() {pattern = "00000001"} : () -> !b8
            gfir.yield %add : !b8
          }
          case [1, 2] {
            %shift = "ac.bits.constant4"() {pattern = "00000010"} : () -> !b8
            gfir.yield %shift : !b8
          }
          default {
            gfir.yield %zero8 : !b8
          }
      %hit = gfir.switch %op : !b3 -> (!b1)
          case [0, 1, 2] {
            %one = "ac.bits.constant4"() {pattern = "1"} : () -> !b1
            gfir.yield %one : !b1
          }
          default {
            %zero = "ac.bits.constant4"() {pattern = "0"} : () -> !b1
            gfir.yield %zero : !b1
          }
      %accepted = "ac.bits.binary"(%hit, %en) {opcode = "and"} : (!b1, !b1) -> !b1
      %committed = gfir.if %accepted : !b1 -> (!b8) {
        %old = gfir.read %seen : (!ac.state<!b8>) -> !b8
        %sum = "ac.bits.binary"(%old, %decoded) {opcode = "add"} : (!b8, !b8) -> !b8
        gfir.write %seen, %sum : (!ac.state<!b8>, !b8) -> ()
        gfir.yield %sum : !b8
      } else {
        %old = gfir.read %seen : (!ac.state<!b8>) -> !b8
        gfir.yield %old : !b8
      }
      %result = ac.struct.create(%decoded, %accepted, %committed) : (!b8, !b1, !b8) -> !SwitchResult
      gfir.yield %result : !SwitchResult
    }
    %result = gfir.result @decode[0] : !SwitchResult
    gfir.yield %result : !SwitchResult
  }
  gfir.root @Decode kind "module" {domains = [{name = "default", edge = "rising", clock = {generated = "pyc_clk"}, reset = {generated = "pyc_rst"}}]}
}
