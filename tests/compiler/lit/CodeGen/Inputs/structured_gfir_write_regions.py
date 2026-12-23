"""Prove non-overlap on bound GFIR writes before either backend runs."""

import argparse
import json
import os
import subprocess
import tempfile
from pathlib import Path

MODULE = """
#two = #ac.static_expr<{kind = "literal", value = {kind = "integer", value = #ac.math_int<2>}, origin = {site = {definition = @Top, ast_path = []}, expansion = []}, location = {path = "test.py", line = 1 : i64, column = 1 : i64, end_line = 1 : i64, end_column = 2 : i64}}>
!b1 = !ac.bits<1>
!b8 = !ac.bits<8>
!Entry = !ac.struct<"Entry">
!Rows = !ac.table<[#two], !Entry>
module attributes {gfir.contract = 1 : i64, gfir.hierarchy = 1 : i64} {
  ac.struct "Entry" fields [{name = "a", type = !b8}, {name = "b", type = !b8}]
  gfir.module @Top() -> () attributes {source_owner = {package = "", path = "test.py"}, input_names = [], output_names = [], domains = ["default"]} {
    %enable = "ac.bits.constant"() <{value = #ac.math_int<0>}> : () -> !b1
    %zero = "ac.bits.constant"() <{value = #ac.math_int<0>}> : () -> !b8
    %init = ac.struct.create(%zero, %zero) : (!b8, !b8) -> !Entry
    %rows = "ac.table.splat"(%init) {shape = [#two]} : (!Entry) -> !Rows
    gfir.var @enabled init %enable : !b1
    gfir.var @state init %init : !Entry
    gfir.var @entries init %rows : !Rows
    gfir.method @update(%at: !b1, %data: !Entry) -> () {
      gfir.write @entries[%at : !b1], %data : !Entry
      gfir.yield
    }
    RULES
    gfir.yield
  }
  gfir.root @Top kind "system" {domains = [{clock = {generated = "pyc_clk"}, edge = "rising", name = "default", reset = {generated = "pyc_rst"}}], execution_policy = {reset = "strict"}}
}
"""

RULE = """
    gfir.rule @NAME() -> () {
      %x = "ac.bits.constant"() <{value = #ac.math_int<7>}> : () -> !b8
      %i = "ac.bits.constant"() <{value = #ac.math_int<0>}> : () -> !b1
      %j = "ac.bits.constant4"() {pattern = "1"} : () -> !b1
      %d = gfir.read @enabled : !b1
      %neg = "ac.bits.unary"(%d) <{opcode = "not"}> : (!b1) -> !b1
      %record = ac.struct.create(%x, %x) : (!b8, !b8) -> !Entry
      BODY
      gfir.yield
    }
"""


def cases():
    a = 'gfir.write @state["a"], %x : !b8'
    b = 'gfir.write @state["b"], %x : !b8'
    row = "gfir.write @entries[%i : !b1], %record : !Entry"
    field = 'gfir.write @entries[%i : !b1], %x {row_fields = ["a"]} : !b8'
    field_b = field.replace('"a"', '"b"')
    all_rows = (
        "%old = gfir.read @entries : !Rows\n      gfir.write @entries, %old : !Rows"
    )
    method = 'gfir.call self["update"](%i, %record) : (!b1, !Entry) -> ()'
    yield "struct-fields", a, b, True
    yield "struct-prefix", a, "gfir.write @state, %record : !Entry", False
    yield "rows", row, row.replace("%i", "%j"), True
    yield "row-fields", field, field_b, True
    yield "same-field", field, field, False
    yield "row-prefix", row, field_b, False
    yield "unknown-row", row, field.replace("%i", "%d"), False
    yield "independent-fields", field, field_b.replace("%i", "%d"), True
    yield "whole-table", all_rows, field, False
    yield "exclusive", "gfir.guard %d : !b1\n      " + all_rows, (
        "gfir.guard %neg : !b1\n      " + field
    ), True
    yield "method-rows", method, method.replace("%i", "%j"), True
    yield "method-overlap", method, field, False


def program(left, right):
    first = RULE.replace("NAME", "left").replace("BODY", left)
    second = RULE.replace("NAME", "right").replace("BODY", right)
    return MODULE.replace("RULES", first + second)


def exercise(opt, out):
    for name, left, right, accept in cases():
        file = out / (name + ".mlir")
        file.write_text(program(left, right))
        args = [
            opt,
            str(file),
            "--gfir-verify",
            "--gfir-print-transactions",
            "-o",
            os.devnull,
        ]
        run = subprocess.run(args, text=True, capture_output=True, timeout=60)
        with (out / "commands.jsonl").open("a") as log:
            print(json.dumps({"command": args, "rc": run.returncode}), file=log)
        (out / (name + ".log")).write_text(run.stderr)
        assert run.returncode == (0 if accept else 1) and not run.stdout, (name, run)
        if accept:
            assert run.stderr.count("transaction root.") == 2, run.stderr
        else:
            assert all(
                x in run.stderr
                for x in (
                    "conflicting writes",
                    "root.left",
                    "root.right",
                    "overlapping regions",
                )
            ), run.stderr
        print("ACCEPT" if accept else "REJECT", name)


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--opt", required=True)
    parser.add_argument("--out", type=Path)
    args = parser.parse_args()
    if not __debug__:
        parser.error("run without Python optimization")
    if args.out:
        args.out.mkdir(exist_ok=True)
        assert not any(args.out.iterdir()), args.out
        exercise(args.opt, args.out.resolve())
    else:
        with tempfile.TemporaryDirectory(prefix="write-regions-") as tmp:
            exercise(args.opt, Path(tmp))


if __name__ == "__main__":
    main()
