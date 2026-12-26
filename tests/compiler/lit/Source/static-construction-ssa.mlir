// Carry a mathematical integer starting at 2^80 through a 2 x 2 domain.
// The last coordinate must see the preceding increments and take the else.
// RUN: %pycircuit_opt %s --gfir-verify -o %t.good
// RUN: %pycircuit_opt %t.good --gfir-verify -o %t.roundtrip
//
// Changing only the condition activates the fourth coordinate. The saved
// active list is now stale, even though all listed indices remain in range.
// RUN: sed 's/"Lt"/"LtE"/' %s > %t.condition
// RUN: not %pycircuit_opt %t.condition --gfir-verify 2>&1 | %FileCheck %s --check-prefix=CONDITION
// CONDITION: active coordinates disagree with static control at 3
//
// Both versions have type i64. The true arm must yield the new binding.
// RUN: sed 's/next)/current)/' %s > %t.stale
// RUN: not %pycircuit_opt %t.stale --gfir-verify 2>&1 | %FileCheck %s --check-prefix=STALE
// STALE: expected the current construction SSA value of "counter"

module attributes {gfir.contract = 1 : i64} {
  gfir.module @Top(%input: !ac.bits<8>) -> (!ac.bits<8>)
      attributes {source_owner = {package = "", path = "carry.py"},
                  input_names = ["input"], output_names = ["output"]} {
    "gfir.static_for"() <{index = "row", count = 2 : i64,
        iter_args = [["counter", #ac.math_int<1208925819614629174706176>]]}> ({
    ^bb0(%row: i64, %initial: i64):
      %end = "gfir.static_for"(%initial) <{index = "column", count = 2 : i64,
          iter_args = [["counter", #ac.math_int<1208925819614629174706176>]]}> ({
      ^bb0(%column: i64, %current: i64):
        %joined = "gfir.static_if"(%current) <{names = ["counter"],
            condition = ["Lt", ["name", "counter"], ["integer", "1208925819614629174706179"]]}> ({
          %next = "gfir.static_bind"(%current) <{names = ["counter"],
              active = array<i32: 0, 1, 2>, targets = [["name", "counter"]],
              expression = ["Add", ["name", "counter"], ["integer", "1"]]}> : (i64) -> i64
          "gfir.static_yield"(%next) <{names = ["counter"]}> : (i64) -> ()
        }, {
          "gfir.static_yield"(%current) <{names = ["counter"]}> : (i64) -> ()
        }) : (i64) -> i64
        "gfir.static_yield"(%joined) <{names = ["counter"]}> : (i64) -> ()
      }) : (i64) -> i64
      "gfir.static_yield"(%end) <{names = ["counter"]}> : (i64) -> ()
    }) : () -> ()
    gfir.yield %input : !ac.bits<8>
  }
  gfir.root @Top kind "module" {domains = []}
}
