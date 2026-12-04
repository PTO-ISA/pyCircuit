#loc = {path = "wide_bit_region.py", line = 1 : i64, column = 1 : i64, end_line = 1 : i64, end_column = 2 : i64}
#origin = {site = {definition = @WideBitRegion, ast_path = []}, expansion = []}
#one = #ac.static_expr<{kind = "literal", location = #loc, origin = #origin, value = {kind = "integer", value = #ac.math_int<1>}}>
#narrow = #ac.static_expr<{kind = "literal", location = #loc, origin = #origin, value = {kind = "integer", value = #ac.math_int<73>}}>
#wide = #ac.static_expr<{kind = "literal", location = #loc, origin = #origin, value = {kind = "integer", value = #ac.math_int<129>}}>
#window = #ac.static_expr<{kind = "literal", location = #loc, origin = #origin, value = {kind = "integer", value = #ac.math_int<56>}}>
#initial = #ac.static_expr<{kind = "literal", location = #loc, origin = #origin, value = {kind = "integer", value = #ac.math_int<340282366920938463463374607431768211457>}}>
!bit = !ac.bits<#one>
!small = !ac.bits<#narrow>
!word = !ac.bits<#wide>

module attributes {gfir.contract = 1 : i64} {
  gfir.module @WideBitRegion(%lhs: !small, %rhs: !small, %base: !word, %pick: !bit, %store: !bit, %permit: !bit)
      -> (!word, !word, !small, !bit)
      attributes {source_owner = {package = "", path = "wide_bit_region.py"},
                  input_names = ["lhs", "rhs", "base", "pick", "store", "permit"],
                  output_names = ["previous", "preview", "window", "less"], domains = ["default"]} {
    %initial = "ac.bits.constant"() {value = #initial} : () -> !word
    gfir.var @total init %initial : !word
    gfir.rule @accumulate(%a = %lhs : !small, %b = %rhs : !small, %base = %base : !word,
                          %pick = %pick : !bit, %store = %store : !bit) -> (!word, !small, !bit) {
      %sum = "ac.bits.binary"(%a, %b) {opcode = "add"} : (!small, !small) -> !small
      %difference = "ac.bits.binary"(%a, %b) {opcode = "sub"} : (!small, !small) -> !small
      %mixed = "ac.bits.binary"(%sum, %difference) {opcode = "xor"} : (!small, !small) -> !small
      %inverse = "ac.bits.unary"(%mixed) {opcode = "not"} : (!small) -> !small
      %factor = "ac.bits.resize"(%inverse) {mode = "zext"} : (!small) -> !word
      %seed = "ac.bits.binary"(%factor, %base) {opcode = "add"} : (!word, !word) -> !word
      %product = "ac.bits.binary"(%seed, %factor) {opcode = "mul"} : (!word, !word) -> !word
      %spread = "ac.bits.binary"(%product, %seed) {opcode = "xor"} : (!word, !word) -> !word
      %wrapped = "ac.bits.binary"(%spread, %base) {opcode = "sub"} : (!word, !word) -> !word
      %multiplied = "ac.bits.binary"(%wrapped, %seed) {opcode = "mul"} : (!word, !word) -> !word
      %start = "ac.bits.binary"(%multiplied, %product) {opcode = "xor"} : (!word, !word) -> !word
      // Extend the mix here.
      %less = "ac.bits.compare"(%start, %base) {predicate = "ult"} : (!word, !word) -> !bit
      %preview = "ac.bits.select"(%pick, %start, %base) : (!bit, !word, !word) -> !word
      %window = "ac.bits.extract"(%preview) {low = #window} : (!word) -> !small
      // This write consumes the preview but also depends on the committed state and control.
      %old = gfir.read @total : !word
      %updated = "ac.bits.binary"(%old, %preview) {opcode = "add"} : (!word, !word) -> !word
      %next = "ac.bits.select"(%store, %updated, %old) : (!bit, !word, !word) -> !word
      gfir.write @total, %next : !word
      gfir.yield %preview, %window, %less : !word, !small, !bit
    }
    gfir.rule @validate(%permit = %permit : !bit) -> () {
      gfir.guard %permit : !bit
      gfir.yield
    }
    %previous = gfir.read @total : !word
    %preview = gfir.result @accumulate[0] : !word
    %window = gfir.result @accumulate[1] : !small
    %less = gfir.result @accumulate[2] : !bit
    gfir.yield %previous, %preview, %window, %less : !word, !word, !small, !bit
  }
  gfir.root @WideBitRegion kind "module" {
    domains = [{name = "default", edge = "rising", clock = {generated = "pyc_clk"}, reset = {generated = "pyc_rst"}}]
  }
}
