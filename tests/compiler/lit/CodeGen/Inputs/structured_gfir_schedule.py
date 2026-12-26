"""Exercise the bound Queue graph and check its projection onto Work."""

import argparse
import json
import re
import subprocess
import sys
import tempfile
from pathlib import Path

sys.dont_write_bytecode = True


def fixture(body, queues="q"):
    """Reuse the verified hierarchy envelope, without the original Rules."""
    base = (
        Path(__file__).with_name("structured-gfir-conditional-writers.mlir").read_text()
    )
    header, module = base.split("  gfir.module ", 1)
    preamble, _ = module.split("    gfir.rule ", 1)
    _, root = base.split("  gfir.root ", 1)
    native, instances = "", ""
    for queue in queues:
        symbol = f"@writers.bench.Bench.__acir_native_{queue}"
        native += (
            f'  gfir.primitive {symbol} native "fifo" version 1 '
            "{depth = 1 : i64, element = !ac.bits<8>, latency = 1 : i64, "
            'ready_policy = "downstream_pop"}\n'
        )
        instances += f"    gfir.instance @{queue} of {symbol}\n"
    return (
        header
        + native
        + "  gfir.module "
        + preamble
        + instances
        + body
        + "\n    gfir.yield\n  }\n  gfir.root "
        + root
    )


def ensure_order(report, expected):
    (order,) = re.findall(r"^order (.*)$", report, re.M)
    assert order.split() == list(dict.fromkeys(order.split())), report
    positions = {}
    for group, owner, rules in re.findall(
        r"^work (\d+) (\S+) segment=\d+ rules=(.*)$", report, re.M
    ):
        for index, local_name in enumerate(rules.split(", ")):
            rule = f"{owner}.{local_name}"
            assert rule not in positions, report
            positions[rule] = int(group), index
    assert set(positions) == set(order.split()), report
    edges = re.findall(r"^edge (\S+) -> (\S+)", report, re.M)
    assert len(edges) == len(expected) and set(edges) == expected, report
    groups = set()
    for start, end in edges:
        assert order.split().index(start) < order.split().index(end), report
        assert positions[start] < positions[end], report
        a, b = positions[start][0], positions[end][0]
        if a != b:
            groups.add((a, b))
    projected = re.findall(r"^work-edge (\d+) -> (\d+)", report, re.M)
    assert len(projected) == len(groups), report
    assert {(int(a), int(b)) for a, b in projected} == groups, report
    return positions


def exercise(args, out):
    import structured_gfir_transactions as tx

    if args.pipeline:
        pipeline = args.pipeline.read_text()
    else:
        # Use the same Python units and hierarchy link as the transaction test.
        generation = out / "transactions"
        generation.mkdir()
        tx.exercise(args, generation)
        pipeline = (
            generation / "queue_rule_pipeline" / "hierarchy" / tx.IR
        ).read_text()

    def check(name, text, edges=(), reject=()):
        source = out / (name + ".mlir")
        source.write_text(text)
        argv = [
            args.emitter,
            str(source),
            "--input-stage",
            "gfir",
            "--target",
            "cpp",
            "--format",
            "schedule",
        ]
        result = subprocess.run(argv, capture_output=True, text=True, timeout=120)
        (out / (name + ".stdout")).write_text(result.stdout)
        (out / (name + ".stderr")).write_text(result.stderr)
        with (out / "commands.jsonl").open("a") as log:
            print(json.dumps({"command": argv, "rc": result.returncode}), file=log)
        if reject:
            assert result.returncode == 1 and not result.stdout, result
            assert all(term in result.stderr for term in reject), result.stderr
            print("REJECT", name)
            return
        assert result.returncode == 0, result.stderr
        positions = ensure_order(result.stdout, set(edges))
        print("ACCEPT", name)
        return result.stdout, positions

    transfer = "root.pipeline.transfer"
    schedule, positions = check(
        "pipeline", pipeline, [("root.consume", transfer), (transfer, "root.produce")]
    )
    assert len(positions) == 6, schedule
    assert (
        positions["root.consume"][0]
        < positions[transfer][0]
        < positions["root.produce"][0]
    )
    assert schedule.count("\naccess ") == 4 and schedule.count("|accepted_pop(") == 2
    for queue in ("ingress", "egress"):
        assert re.search(rf"root.pipeline.{queue} .*pushes=1 pops=1 peeks=0", schedule)
    policy = 'ready_policy = "downstream_pop"'
    local = 'ready_policy = "local_occupancy"'
    assert pipeline.count(policy) == 2
    report, _ = check("local", pipeline.replace(policy, local))
    assert "|accepted_pop(" not in report and report.count("check=space\n") == 2
    (call,) = re.findall(r'^ +gfir.call @pipeline\["put"\].*$', pipeline, re.M)
    check(
        "duplicate-method",
        pipeline.replace(call, call + "\n" + call),
        reject=(
            "Queue physical port conflict",
            "root.pipeline.ingress.push",
            "root.produce",
            "root.pipeline.put",
        ),
    )

    push = 'gfir.call @q["in"](%value) : (!ac.bits<8>) -> ()'
    pop = '%head = gfir.call @q["out"]() : () -> !ac.bits<8>'
    own = fixture(
        f"""
    gfir.rule @replace() -> () {{
      %value = gfir.read @shared : !ac.bits<8>
      {pop}
      {push}
      gfir.yield
    }}"""
    )
    ordered = f"{pop}\n      {push}"
    report, _ = check("prior-pop", own)
    assert "check=space|prior_pop(0)" in report, report
    report, _ = check("later-pop", own.replace(ordered, f"{push}\n      {pop}"))
    assert "check=space\n" in report, report
    report, _ = check("peek", own.replace('["out"]', '["view"]'))
    assert "check=space\n" in report and "peeks=1" in report, report
    loop = fixture(
        f"""
    gfir.rule @repeat() -> () {{
      %initial = gfir.read @shared : !ac.bits<8>
      %done:2 = gfir.loop range 1 init(%initial) : (!ac.bits<8>) -> (!ac.bits<8>, !ac.bits<1>) {{
      ^bb0(%i: i64, %value: !ac.bits<8>):
        {push}
        gfir.step(%value) : (!ac.bits<8>)
      }}
      gfir.yield
    }}"""
    )
    check("single-trip", loop)
    check(
        "repeated",
        loop.replace("range 1", "range 2"),
        reject=("root.q.push", "loop may issue more than one request", "root.repeat"),
    )
    raw = '    %ready = gfir.call @q["raw_in"](%off, %zero) : (!ac.bits<1>, !ac.bits<8>) -> !ac.bits<1>\n'
    check(
        "raw-conflict",
        own.replace("    gfir.rule", raw + "    gfir.rule"),
        reject=("Queue physical port conflict", "raw and transactional", "root.q.push"),
    )
    status = fixture(
        f"""
    %status:3 = gfir.call @q["raw_status"]() : () -> (!ac.bits<1>, !ac.bits<1>, !ac.bits<8>)
    gfir.rule @watch(%ready = %status#0 : !ac.bits<1>) -> () {{
      gfir.guard %ready : !ac.bits<1>
      gfir.yield
    }}
    gfir.rule @take() -> () {{
      {pop}
      gfir.yield
    }}"""
    )
    report, _ = check("ready", status, [("root.take", "root.watch")])
    assert "pop=0 ready" in report, report
    check("valid", status.replace("%status#0", "%status#1"))
    check(
        "ready-cycle",
        status.replace("      " + pop, "").replace(
            "      gfir.guard", "      " + pop + "\n      gfir.guard"
        ),
        reject=("Queue dependency cycle", "root.watch", "root.q", "pop -> ready"),
    )

    template = """
    gfir.rule @RULE() -> () {
      %value = gfir.read @shared : !ac.bits<8>
      %on = gfir.read @enable : !ac.bits<1>
      %negated = "ac.bits.unary"(%on) <{opcode = "not"}> : (!ac.bits<1>) -> !ac.bits<1>
      gfir.if %COND : !ac.bits<1> -> () {
        REQUEST
        gfir.yield
      } else {
        gfir.yield
      }
      gfir.yield
    }"""

    def branch(rule, condition, request):
        return (
            template.replace("RULE", rule)
            .replace("COND", condition)
            .replace("REQUEST", request)
        )

    exclusive = fixture(branch("a", "on", push) + branch("b", "negated", push))
    check("exclusive", exclusive)
    check(
        "overlap",
        exclusive.replace("gfir.if %negated", "gfir.if %on"),
        reject=("Queue physical port conflict", "root.q.push", "root.a", "root.b"),
    )

    # Opposite conditions do not remove edges in the first static graph.
    def move(src, dest):
        return (
            pop.replace("@q", "@" + src) + "\n        " + push.replace("@q", "@" + dest)
        )

    ring = fixture(
        branch("a", "on", move("p", "q")) + branch("b", "negated", move("q", "p")), "pq"
    )
    check(
        "ring",
        ring,
        reject=(
            "Queue dependency cycle",
            "root.a",
            "root.b",
            "root.p",
            "root.q",
            "downstream_pop",
            "pop -> push",
        ),
    )
    report, groups = check(
        "broken-ring", ring.replace(policy, local, 1), [("root.b", "root.a")]
    )
    assert groups["root.a"][0] == groups["root.b"][0], report


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--emitter", required=True)
    parser.add_argument("--out", type=Path)
    parser.add_argument("--pipeline", type=Path, help="existing hierarchy GFIR")
    parser.add_argument("--repo", type=Path)
    for option in ("source-compiler", "linker", "opt"):
        parser.add_argument("--" + option)
    parser.set_defaults(baseline=None)
    args = parser.parse_args()
    if not __debug__:
        parser.error("run this test without Python optimization")
    if not args.pipeline and not (
        args.repo and args.source_compiler and args.linker and args.opt
    ):
        parser.error("pass --pipeline, or --repo --source-compiler --linker --opt")
    if args.out:
        args.out.mkdir(exist_ok=True)
        assert not any(args.out.iterdir()), args.out
        exercise(args, args.out.resolve())
    else:
        with tempfile.TemporaryDirectory(prefix="gfir-schedule-") as directory:
            exercise(args, Path(directory))


if __name__ == "__main__":
    main()
