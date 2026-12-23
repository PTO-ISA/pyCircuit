"""Regression for the difference between a state read and an old-value Rule result."""

import argparse
import json
import subprocess
import sys
import tempfile
from pathlib import Path


def fixture(*, queue=False, child=False, snapshot=True):
    # The consumer precedes the producer in definition/instance order.
    # A committed read by itself has no producer, but the result carrying
    # it is published only when the producing Rule has completed.
    saved = """
    %seven = "ac.bits.constant"() <{value = #ac.math_int<7>}> : () -> !ac.bits<8>
    gfir.var @saved init %seven : !ac.bits<8>"""
    producer = """
    gfir.rule @serve() -> (!ac.bits<8>) {
      %old = gfir.read @saved : !ac.bits<8>
      %one = "ac.bits.constant"() <{value = #ac.math_int<1>}> : () -> !ac.bits<8>
      gfir.write @saved, %one : !ac.bits<8>
      gfir.yield %old : !ac.bits<8>
    }
    %out = gfir.result @serve[0] : !ac.bits<8>"""
    if not snapshot:
        producer = producer.replace("gfir.yield %old", "gfir.yield %one")
    primitive = instance = push = provider = ""
    if queue:
        primitive = """
  gfir.primitive @ports.Dut.__acir_native_q native "fifo" version 1 {depth = 1 : i64, element = !ac.bits<8>, latency = 1 : i64, ready_policy = "local_occupancy"}"""
        instance = "\n    gfir.instance @q of @ports.Dut.__acir_native_q"
        push = '\n      gfir.call @q["in"](%x) : (!ac.bits<8>) -> ()'
    if child:
        provider = """
  gfir.module @ports.Provider() -> (!ac.bits<8>) attributes {domains = ["default"], input_names = [], output_names = ["data"], source_owner = {package = "", path = "ports.py"}} {"""
        provider += (
            saved
            + producer
            + """
    gfir.yield %out : !ac.bits<8>
  }"""
        )
        saved = "\n    gfir.instance @source of @ports.Provider"
        producer = "\n    %out = gfir.call @source() : () -> !ac.bits<8>"
    return (
        """
module attributes {ac.source_units = [{package = "", path = "ports.py"}], gfir.contract = 1 : i64, gfir.hierarchy = 1 : i64, gfir.profile = "pycircuit-v1"} {"""
        + primitive
        + provider
        + """
  gfir.module @ports.Dut() -> (!ac.bits<8>) attributes {domains = ["default"], input_names = [], output_names = ["seen"], source_owner = {package = "", path = "ports.py"}} {
    %zero = "ac.bits.constant"() <{value = #ac.math_int<0>}> : () -> !ac.bits<8>
    gfir.var @seen init %zero : !ac.bits<8>"""
        + instance
        + saved
        + """
    gfir.rule @consume(%x = %out : !ac.bits<8>) -> () {"""
        + push
        + """
      gfir.write @seen, %x : !ac.bits<8>
      gfir.yield
    }"""
        + producer
        + """
    %result = gfir.read @seen : !ac.bits<8>
    gfir.yield %result : !ac.bits<8>
  }
  gfir.root @ports.Dut kind "module" {domains = [{clock = {generated = "pyc_clk"}, edge = "rising", name = "default", reset = {generated = "pyc_rst"}}], execution_policy = {reset = "strict"}}
}
"""
    )


def exercise(args, out):
    def run(*command):
        argv = list(map(str, command))
        result = subprocess.run(argv, capture_output=True, text=True, timeout=120)
        with (out / "commands.jsonl").open("a") as log:
            print(
                json.dumps(
                    {"command": argv, "rc": result.returncode, "stderr": result.stderr}
                ),
                file=log,
            )
        assert not result.returncode, result
        return result.stdout

    for name, options in (
        ("queue", {"queue": True}),
        ("plain", {"snapshot": False}),
        ("child", {"child": True}),
    ):
        directory = out / name
        directory.mkdir()
        source = directory / "case.mlir"
        source.write_text(fixture(**options))
        cmd = [args.emitter, source, "--input-stage", "gfir", "--target", "cpp"]
        schedule = run(*cmd, "--format", "schedule")
        (directory / "schedule.log").write_text(schedule)
        producer = "root.source.serve" if name == "child" else "root.serve"
        assert f"edge {producer} -> root.consume result\n" in schedule, schedule
        assert f"order {producer} root.consume\n" in schedule, schedule

        bundle = directory / "model.json"
        bundle.write_text(run(*cmd))
        model = directory / "model"
        run(sys.executable, Path(__file__).with_name("unpack_bundle.py"), bundle, model)
        expected = 1 if name == "plain" else 7
        probe = directory / "probe.cpp"
        probe.write_text(
            '#include "sources/ports/Dut.hpp"\n'
            "int main() {\n"
            "    ports::Dut dut;\n"
            "    dut.Work();\n"
            "    if (!dut.CanXfer() || !dut.fire_consume) return 1;\n"
            "    dut.Xfer();\n"
            + (
                "    if (!dut.queue_q.valid() || dut.queue_q.front().value() != 7) return 2;\n"
                if name == "queue"
                else ""
            )
            + f"    return dut.state_seen.value() == {expected} ? 0 : 3;\n"
            "}\n"
        )
        binary = directory / "probe"
        run(
            args.cxx,
            "-std=c++20",
            "-pthread",
            "-I" + str(args.include),
            "-I" + str(model),
            probe,
            "@" + str(model / "sources.rsp"),
            args.runtime,
            "-o",
            binary,
        )
        run(binary)
        print(name, producer, "-> root.consume", "seen", expected)


def main():
    parser = argparse.ArgumentParser()
    for name in ("emitter", "cxx", "include", "runtime"):
        parser.add_argument("--" + name, required=True)
    parser.add_argument("--out", type=Path)
    args = parser.parse_args()
    if not __debug__:
        parser.error("run without Python optimization")
    if args.out:
        args.out.mkdir(exist_ok=True)
        assert not any(args.out.iterdir()), args.out
        exercise(args, args.out.resolve())
    else:
        with tempfile.TemporaryDirectory(prefix="result-schedule-") as tmp:
            exercise(args, Path(tmp))


if __name__ == "__main__":
    main()
