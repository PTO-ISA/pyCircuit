"""Check state ownership and ordered Rule effects after a hierarchy link."""

import argparse
import hashlib
import json
import os
import re
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

EXAMPLES = {
    "sibling_aliases": ("SiblingAliases", 4),
    "sibling_atomic": ("SiblingAtomic", 5),
    "queue_rule_pipeline": ("QueueRulePipelineSystem", 3),
}
IR = "design.gfir.mlir"


def sha(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def transactions(text):
    """Keep each Rule's effects separate even if the Rule order changes."""
    records = {}
    active = None
    for line in text.splitlines():
        words = re.sub(r"^\s*(?:\d+\s+)?", "", line).split()
        if not words:
            continue
        if words[0] == "transaction":
            active = words[1]
            assert active not in records, f"duplicate {line}"
            records[active] = []
        elif active:
            records[active].append(" ".join(words))
    return records


def write_targets(text):
    """Compare actual Rule/state bindings independently of C++ storage layout."""
    return sorted(
        (rule, step.split()[1])
        for rule, steps in transactions(text).items()
        for step in steps
        if step.startswith("write ")
    )


def check_effects(text, expected):
    records = transactions(text)
    assert records.keys() == expected.keys(), (records.keys(), expected.keys())
    for rule, effects in expected.items():
        # An ordered subsequence allows extra source and proof details.
        lines = iter(records[rule])
        for effect in effects:
            assert any(
                line == effect or line.startswith(effect + " ") for line in lines
            ), (rule, "expected next effect", effect, records[rule])


def parse_report(text):
    """Resolve identities and call sites before comparing the example traces."""
    instances, refs, owners, resources = {}, {}, {}, set()
    rules, guards, conditions, sources = {}, {}, {}, {}
    current = None
    for line in text.splitlines():
        if not line.strip():
            continue
        words = line.split()
        kind = words[0]
        if kind == "instance":
            assert words[2] == "definition" and words[1] not in instances, line
            instances[words[1]] = words[3]
        elif kind == "ref":
            assert words[2] == "->" and words[1] not in refs, line
            refs[words[1]] = words[3]
        elif kind == "owner":
            assert words[2] == "commit" and words[1] not in owners, line
            assert words[1].rsplit(".", 1)[0] == words[3], line
            owners[words[1]] = words[4]
        elif kind == "resource":
            assert words[1] not in resources, line
            resources.add(words[1])
        elif kind == "transaction":
            current = words[1]
            assert current not in rules and words[2].startswith("guards="), line
            guards[current] = words[2].split("=", 1)[1]
            rules[current] = []
        elif kind == "condition":
            assert words[1] not in conditions and words[1] != "0", line
            assert words[2].startswith("parent="), line
            conditions[words[1]] = (words[2].split("=", 1)[1], words[3])
        elif kind != "stats":
            assert current is not None, line
            # Keep source expressions intact, including e.g. 'ne #ac.math_int<1>'.
            label, *pairs = re.split(r"\s+(\w+)=", line.strip())
            fields = dict(zip(pairs[::2], pairs[1::2], strict=True))
            assert 2 * len(fields) == len(pairs), line
            assert all(
                fields.get(k, "").isdigit() for k in ("step", "frame", "path")
            ), line
            if kind in ("guard", "if"):
                literal = fields.get("requires", "")
                assert re.fullmatch(r"!?v\d+", literal) and fields.get("source"), line
                atom = literal.lstrip("!")
                assert (
                    sources.setdefault(atom, fields["source"]) == fields["source"]
                ), line
            rules[current].append((label, fields))

    def path(identifier):
        terms, seen = [], set()
        while identifier != "0":
            assert identifier in conditions and identifier not in seen, identifier
            seen.add(identifier)
            identifier, literal = conditions[identifier]
            assert (
                re.fullmatch(r"!?v\d+", literal) and literal.lstrip("!") in sources
            ), literal
            terms.append(literal)
        return tuple(reversed(terms))

    def predicate(literal):
        return ("!" if literal.startswith("!") else "") + sources[literal.lstrip("!")]

    for identifier in conditions:
        path(identifier)
    writers = {state: set() for state in owners}
    traces = {}
    for rule, effects in rules.items():
        # A step is local to its Rule. Enter a new frame at a call and leave it
        # at the corresponding return. The frame number itself has no meaning.
        stack = [(None, rule.rsplit(".", 1)[0], ())]
        frames, writes, steps = {}, {}, set()
        required, trace = [], []
        for label, fields in effects:
            assert stack, (rule, label)
            caller, module, prefix = stack[-1]
            step, frame = fields["step"], fields["frame"]
            assert step not in steps, (rule, "duplicate step", step)
            steps.add(step)
            assert fields.get("caller") == caller, (
                rule,
                label,
                "caller",
                caller,
                fields,
            )
            assert frames.setdefault(caller, frame) == frame, (rule, label, fields)
            terms = path(fields["path"])
            assert terms[: len(prefix)] == prefix, (rule, label, terms, prefix)
            kind, _, target = label.partition(" ")
            if kind == "call":
                receiver = target.rsplit(".", 1)[0]
                assert receiver in instances, (rule, label)
                stack.append((step, receiver, terms))
            elif kind == "return":
                assert terms == prefix, (rule, "return path", terms, prefix)
                stack.pop()
            elif kind in ("read", "write"):
                assert target in owners and target.rsplit(".", 1)[0] == module, (
                    rule,
                    label,
                )
                # These three examples have no merged candidates. An access
                # sees the last write to this actual state in this Rule alone.
                assert fields.get("candidate") == writes.get(target), (
                    rule,
                    label,
                    "expected prior write",
                    writes.get(target),
                    fields,
                )
                if kind == "write":
                    writes[target] = step
                    writers[target].add(rule)
            elif kind == "queue":
                queue = target.rsplit(".", 1)[0]
                assert queue in resources and queue.rsplit(".", 1)[0] == module, (
                    rule,
                    label,
                )
            elif kind in ("if", "guard"):
                literal = fields["requires"]
                label += " " + predicate(literal)
                if kind == "guard" and not terms:
                    required.append(literal)
            if kind not in ("read", "write"):
                assert "candidate" not in fields, (rule, label, fields)
            if terms:
                label += " when " + " && ".join(map(predicate, terms))
            trace.append(label)
        assert not stack, (rule, "missing return", stack)
        assert len(set(frames.values())) == len(frames), (rule, "reused frame", frames)
        assert path(guards[rule]) == tuple(required), (
            rule,
            "guard path",
            guards[rule],
            required,
        )
        traces[rule] = trace

    for state, count in owners.items():
        assert count == f"writers={len(writers[state])}", (state, count, writers[state])
    return instances, refs, resources, traces


def check_example(name, text):
    instances, refs, resources, traces = parse_report(text)
    top, count = EXAMPLES[name]
    assert len(set(instances.values())) == count, instances
    assert instances.get("root") == f"example_{name}.bench.{top}", instances

    # Expected operations come from the original examples. Keep the return
    # boundaries, condition polarity and per-Rule order, not the numeric IDs.
    def call(method, *effects):
        return ["call " + method, *effects, "return"]

    def branch(test, *effects):
        return ["if " + test, *(e + " when " + test for e in effects)]

    expected_resources = set()
    if name == "sibling_aliases":
        children = {
            "shared": "Counter",
            "independent": "Counter",
            "Relay": "Relay",
            "Relay.Stepper": "Stepper",
        }
        expected_refs = {
            "root.Relay.counter": "root.shared",
            "root.Relay.Stepper.counter": "root.shared",
        }
        increment = call(
            "root.shared.increment",
            "read root.shared.count",
            "write root.shared.count",
            "read root.shared.count",
        )
        expected = {
            "root.Relay.Stepper.step_twice": [
                *increment,
                *increment,
                *call("root.shared.read", "read root.shared.count"),
                "effect log",
                "return",
            ],
            "root.observe_independent": [
                *call("root.independent.read", "read root.independent.count"),
                "effect log",
                "return",
            ],
        }
    elif name == "sibling_atomic":
        children = {
            "counter": "Counter",
            "ledger": "Ledger",
            "Writer": "Writer",
            "Reader": "Reader",
        }
        expected_refs = {
            f"root.{client}.{owner}": f"root.{owner}"
            for client in ("Reader", "Writer")
            for owner in ("counter", "ledger")
        }
        ledger = call("root.ledger.read", "read root.ledger.total")
        expected = {
            "root.Writer.transfer": [
                *call(
                    "root.counter.increment",
                    "read root.counter.count",
                    "write root.counter.count",
                ),
                *call(
                    "root.ledger.record",
                    "guard root.phase ne #ac.math_int<1>",
                    "read root.ledger.total",
                    "write root.ledger.total",
                ),
                "return",
            ],
            "root.Reader.observe": [
                *call("root.counter.read", "read root.counter.count"),
                *ledger,
                "effect log",
                "return",
            ],
            "root.advance": [
                *call("root.counter.committed", "read root.counter.count"),
                *ledger,
                "effect log",
                "read root.phase",
                "write root.phase",
                "return",
            ],
        }
    else:
        children = {
            "pipeline": "QueueRulePipeline",
            "pipeline.accumulator": "Accumulator",
        }
        expected_refs = {}
        expected_resources = {"root.pipeline.ingress", "root.pipeline.egress"}
        total = "root.pipeline.accumulator.total"
        checks = [
            "read root.sent",
            "effect assert",
            "read root.received",
            "effect assert",
            "effect assert",
            "effect assert",
        ]
        expected = {
            "root.produce": [
                "read root.sent",
                *branch(
                    "root.sent ult #ac.math_int<4>",
                    "read root.sent",
                    "read root.sent",
                    *call("root.pipeline.put", "queue root.pipeline.ingress.in"),
                    "read root.sent",
                    "write root.sent",
                ),
                "return",
            ],
            "root.consume": [
                "read root.cycle",
                "guard root.cycle uge #ac.math_int<6>",
                *call("root.pipeline.get", "queue root.pipeline.egress.out"),
                "read root.received",
                "read root.received",
                "write root.received",
                "effect assert",
                "effect assert",
                "read root.cycle",
                "effect log",
                "return",
            ],
            "root.inspect": [
                *call(
                    "root.pipeline.snapshot",
                    *call("root.pipeline.accumulator.snapshot", "read " + total),
                    "read root.pipeline.transferred",
                ),
                "read root.cycle",
                "read root.sent",
                "read root.received",
                "effect log",
                "read root.cycle",
                *branch("root.cycle eq #ac.math_int<5>", *checks),
                "read root.cycle",
                *branch("root.cycle eq #ac.math_int<10>", *checks),
                "return",
            ],
            "root.tick": ["read root.cycle", "write root.cycle", "return"],
            "root.pipeline.transfer": [
                "queue root.pipeline.ingress.out",
                *call(
                    "root.pipeline.accumulator.add",
                    "loop",
                    "read " + total,
                    "write " + total,
                    "read " + total,
                ),
                "read root.pipeline.transferred",
                "write root.pipeline.transferred",
                "queue root.pipeline.egress.in",
                "return",
            ],
            "root.pipeline.progress": [
                "read root.pipeline.transferred",
                "effect log",
                "return",
            ],
        }

    assert {k: v for k, v in instances.items() if k != "root"} == {
        "root." + path: f"example_{name}.{name}.{definition}"
        for path, definition in children.items()
    }, instances
    assert refs == expected_refs, (refs, expected_refs)
    assert resources == expected_resources, (resources, expected_resources)
    assert traces.keys() == expected.keys(), (traces.keys(), expected.keys())
    for rule, wanted in expected.items():
        actual = traces[rule]
        assert len(actual) == len(wanted), (rule, len(actual), len(wanted), actual)
        for actual_op, wanted_op in zip(actual, wanted, strict=True):
            assert actual_op == wanted_op, (rule, actual_op, wanted_op)


def check_mutations(reports):
    """A stable but wrong printer can pass all three readback comparisons."""
    alias, atomic, queue = "sibling_aliases", "sibling_atomic", "queue_rule_pipeline"

    def reject(name, label, before, after, count=1):
        original = reports[name]
        changed, n = re.subn(before, after, original, flags=re.M)
        assert n == count and changed != original, (label, n)
        try:
            check_example(name, changed)
        except AssertionError:
            print(f"REJECT mutation {name} {label}")
        else:
            raise AssertionError(f"{name}: accepted mutation {label}")

    request = r"^  queue root\.pipeline\.ingress\.in .*\n"
    reject(atomic, "reverse guard", r"root\.phase ne ", "root.phase eq ")
    reject(
        atomic,
        "redirect Reader",
        r"ref root\.Reader\.counter -> root\.counter",
        "ref root.Reader.counter -> root.ledger",
    )
    reject(
        queue,
        "remove resources",
        r"^resource root\.pipeline\.(ingress|egress)\n",
        "",
        2,
    )
    reject(queue, "duplicate request", request, lambda m: m[0] * 2)
    reject(
        queue,
        "unconditional request",
        request,
        lambda m: re.sub(r"path=\d+", "path=0", m[0]),
    )

    # Corrupt the read before the second increment, independently of the
    # step and frame numbers assigned by the printer.
    reads = re.findall(
        r"^  read root\.shared\.count .* candidate=\d+.*$", reports[alias], re.M
    )
    assert len(reads) == 4, reads
    missing = 1 + max(map(int, re.findall(r"step=(\d+)", reports[alias])))
    reject(
        alias,
        "nonexistent candidate",
        re.escape(reads[1]),
        re.sub(r"candidate=\d+", f"candidate={missing}", reads[1]),
    )
    reject(queue, "remove request", request, "")
    reject(atomic, "change owner", r"commit root\.counter ", "commit root.ledger ")


def check_baseline(reference, base, actual):
    # A stale baseline or changed example would invalidate this comparison.
    digests = {}
    for line in (reference / "inputs.sha256").read_text().splitlines():
        digest, path = line.split(maxsplit=1)
        digests[Path(path).name] = digest
    for unit in (base.name, "bench"):
        source = base / (unit + ".py")
        assert sha(source) == digests[source.name], source
    old = reference / "gfir" / IR
    assert sha(old) == digests[IR], old
    assert old.read_bytes() == actual.read_bytes(), (old, actual)
    print(f"BASELINE {base.name} {sha(actual)}")


def exercise(args, out):
    repo = args.repo.resolve()
    env = dict(
        os.environ,
        PYTHONPATH=str(repo / "python"),
        PYTHONDONTWRITEBYTECODE="1",
        PYCIRCUIT_SOURCE_COMPILER=args.source_compiler,
        PYCIRCUIT_LINKER=args.linker,
        PYCIRCUIT_OPT=args.opt,
    )
    elsewhere = out / "elsewhere"
    elsewhere.mkdir()

    def run(*command, status=0):
        argv = list(map(str, command))
        result = subprocess.run(
            argv, env=env, cwd=elsewhere, text=True, capture_output=True, timeout=300
        )
        record = {
            "command": argv,
            "cwd": str(elsewhere),
            "rc": result.returncode,
            "stdout": result.stdout,
            "stderr": result.stderr,
        }
        with (out / "commands.jsonl").open("a", encoding="utf-8") as log:
            print(json.dumps(record), file=log)
        assert result.returncode == status, record
        return result

    def report(path, target):
        result = run(
            args.opt,
            path,
            "--gfir-verify",
            "--gfir-print-transactions",
            "-o",
            os.devnull,
        )
        target.write_text(result.stderr, encoding="utf-8")
        assert result.stderr.strip() and not result.stdout, result
        return result.stderr

    reports = {}
    for name, (top, definitions) in EXAMPLES.items():
        base = repo / "examples" / name
        d = out / name
        units = d / "units"
        units.mkdir(parents=True)
        package = "example_" + name
        sources, imports = [], []
        for unit in (name, "bench"):
            unit_dir = units / unit
            run(
                sys.executable,
                "-m",
                "pycircuit.cli",
                "compile",
                "-c",
                base / (unit + ".py"),
                "--source-root",
                base,
                "--package-prefix",
                package,
                *imports,
                "-o",
                unit_dir,
            )
            sources += [
                "--body",
                unit_dir / (unit + ".acir"),
                "--header",
                unit_dir / (unit + ".interface.acir"),
            ]
            imports += ["-I", unit_dir]
        for mode, options in (("default", []), ("hierarchy", ["--preserve-hierarchy"])):
            run(
                args.linker,
                *sources,
                "--top",
                f"{package}.bench.{top}",
                *options,
                "--output",
                d / mode,
            )
            run(args.linker, "--verify-only", "--design", d / mode)
        default = d / "default" / IR
        source = d / "hierarchy" / IR
        assert "gfir.hierarchy" not in default.read_text(), name
        assert "gfir.hierarchy = 1 : i64" in source.read_text(), name
        assert (
            len(re.findall(r"^\s*gfir\.module @", source.read_text(), re.M))
            == definitions
        )
        if args.baseline:
            check_baseline(args.baseline / name, base, default)
        isolated = d / "isolated"
        isolated.mkdir()
        for file in (IR, "gfir.json"):
            shutil.copyfile(d / "hierarchy" / file, isolated / file)
        run(args.linker, "--verify-only", "--design", isolated)
        reprint = d / "reprinted.mlir"
        run(args.opt, isolated / IR, "--gfir-verify", "-o", reprint)
        run(args.opt, reprint, "--gfir-verify", "-o", os.devnull)
        assert reprint.read_bytes() == source.read_bytes(), name
        text = report(source, d / "transactions.txt")
        assert report(reprint, d / "transactions.reprinted.txt") == text, name
        assert report(isolated / IR, d / "transactions.isolated.txt") == text, name
        check_example(name, text)
        reports[name] = text
        print(
            f"CASE {name} definitions={definitions} transactions={len(transactions(text))} "
            f"sha256={sha(source)}"
        )

    check_mutations(reports)

    # The negative differs only in the second branch condition. Check it as
    # a standalone file, so no outdated package digest can mask the conflict.
    d = out / "conditional"
    d.mkdir()
    good = d / "exclusive.mlir"
    shutil.copyfile(
        Path(__file__).with_name("structured-gfir-conditional-writers.mlir"), good
    )
    run(args.opt, good, "--gfir-verify", "-o", d / "reprinted.mlir")
    text = report(good, d / "transactions.txt")
    check_effects(
        text,
        {
            "root.rule_a": ["write root.count_a", "write root.shared"],
            "root.rule_b": ["write root.count_b", "write root.shared"],
        },
    )
    print("ACCEPT complementary writes with two unconditional counters")
    bad = d / "overlap.mlir"
    original = good.read_text()
    assert original.count("gfir.if %disabled") == 1
    bad.write_text(original.replace("gfir.if %disabled", "gfir.if %enabled"))
    for option in ("--gfir-verify", "--gfir-print-transactions"):
        result_file = d / (option[2:] + ".mlir")
        failed = run(args.opt, bad, option, "-o", result_file, status=1)
        (d / (option[2:] + ".log")).write_text(failed.stderr)
        assert not failed.stdout and not result_file.exists(), failed
        first = next(
            (line for line in failed.stderr.splitlines() if "error:" in line), ""
        )
        assert "shared" in first and re.search(
            r"writ|conflict|overlap", first, re.I
        ), first
        assert all(
            rule in failed.stderr for rule in ("rule_a", "rule_b")
        ), failed.stderr
        assert not re.search(r"^\s*transaction ", failed.stderr, re.M), failed.stderr
        print(f"REJECT overlapping writes {option} {first}")


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--repo", required=True, type=Path)
    for option in ("source-compiler", "linker", "opt"):
        parser.add_argument("--" + option, required=True)
    parser.add_argument(
        "--out", type=Path, help="fresh directory for persistent evidence"
    )
    parser.add_argument(
        "--baseline",
        type=Path,
        help="reference evidence with hashes of the three examples",
    )
    args = parser.parse_args()
    if not __debug__:
        parser.error("run this test without Python optimization")
    if args.out:
        args.out.mkdir(exist_ok=True)
        assert not any(args.out.iterdir()), args.out
        exercise(args, args.out.resolve())
    else:
        with tempfile.TemporaryDirectory(prefix="gfir-transactions-") as directory:
            exercise(args, Path(directory).resolve())


if __name__ == "__main__":
    main()
