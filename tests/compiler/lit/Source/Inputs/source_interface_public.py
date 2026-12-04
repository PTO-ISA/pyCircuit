"""Saved Structured artifacts, interface authority and protected publication."""

import argparse
import ast
import hashlib
import json
import os
import re
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

parser = argparse.ArgumentParser()
for name in ("repo", "source-compiler", "linker", "emitter", "optimizer", "scratch"):
    parser.add_argument("--" + name, required=True)
parser.add_argument("--query-checks", choices=("syntax", "admission", "resources"))
parser.add_argument("--method-checks", choices=("publication", "admission"))
parser.add_argument("--helper-checks", action="store_true")
args = parser.parse_args()
repo = Path(args.repo).resolve()
scratch = Path(args.scratch).resolve()
scratch.mkdir(parents=True, exist_ok=True)
private = tempfile.TemporaryDirectory(prefix="interface-", dir=scratch)
root = Path(private.name)
source = root / "source"
source.mkdir()
fixtures = Path(__file__).resolve().parent
for name in ("source_interface_child.py", "source_interface_parent.py"):
    shutil.copyfile(fixtures / name, source / name)
env = dict(
    os.environ,
    PYTHONPATH=str(repo / "python"),
    PYTHONDONTWRITEBYTECODE="1",
    PYCIRCUIT_SOURCE_COMPILER=args.source_compiler,
    PYCIRCUIT_LINKER=args.linker,
    PYCIRCUIT_EMITTER=args.emitter,
    PYCIRCUIT_OPT=args.optimizer,
)
commands = []


def run(command, accepted=True):
    result = subprocess.run(
        list(map(str, command)),
        cwd=repo,
        env=env,
        capture_output=True,
        text=True,
        # Source-unit compiles legitimately take ~40 s on the ARM64 dev
        # box (instrumented); 30 s killed healthy invocations and made
        # the extraction cases flap with machine load.
        timeout=300,
    )
    row = {
        "command": list(map(str, command)),
        "exit_status": result.returncode,
        "stdout": result.stdout,
        "stderr": result.stderr,
    }
    commands.append(row)
    (scratch / "commands.json").write_text(json.dumps(commands, indent=2) + "\n")
    assert (
        "Assertion failed" not in result.stderr and "Traceback" not in result.stderr
    ), row
    assert result.returncode == (0 if accepted else 1), row
    if not accepted:
        assert result.stderr.strip(), row
    return result


def cli(*arguments, accepted=True):
    return run([sys.executable, "-m", "pycircuit.cli", *arguments], accepted)


def compile_unit(name, output, imports=(), replace=False, accepted=True):
    command = [
        "compile",
        "-c",
        source / name,
        "--source-root",
        source,
        "--package-prefix",
        "interfaces",
        "-o",
        output,
    ]
    for unit in imports:
        command.extend(("-I", unit))
    if replace:
        command.append("--replace")
    return cli(*command, accepted=accepted)


def payload(unit, kind):
    receipt = json.loads((unit / "unit.json").read_text())
    return unit / receipt["files"][kind]


def snapshot(directory):
    return {
        path.relative_to(directory).as_posix(): path.read_bytes()
        for path in directory.rglob("*")
        if path.is_file()
    }


def verify_pair(unit):
    run(
        [
            args.linker,
            "--verify-only",
            "--body",
            payload(unit, "body"),
            "--header",
            payload(unit, "interface"),
        ]
    )
    return payload(unit, "interface").read_text()


def source_effects(node, path=()):
    if isinstance(node, ast.Assert):
        yield path, ("assert", node.lineno, node.col_offset + 1)
    elif isinstance(node, ast.Expr) and isinstance(node.value, ast.Call):
        callee = node.value.func
        if (
            isinstance(callee, ast.Attribute)
            and isinstance(callee.value, ast.Name)
            and callee.value.id == "ac"
            and callee.attr in ("log", "report")
        ):
            yield path, (callee.attr, node.lineno, node.col_offset + 1)
    for field, child in ast.iter_fields(node):
        if isinstance(child, ast.AST):
            yield from source_effects(child, (*path, field))
        elif isinstance(child, list):
            for index, item in enumerate(child):
                if isinstance(item, ast.AST):
                    yield from source_effects(item, (*path, field, index))


def verify_effect_sources(body, text, definition):
    expected = dict(source_effects(ast.parse(text)))
    effects = re.findall(
        r"ac\.source\.effect (assert|log|report)(?=[ (])[^\n]+?"
        r"site = \{ast_path = \[(.*?)\], definition = @([\w.]+)\}",
        body,
    )
    assert len(effects) == len(expected), effects
    seen = set()
    for kind, encoded_path, owner in effects:
        path = tuple(
            field if field else int(index)
            for field, index in re.findall(
                r'name = "(\w+)"|value = (\d+) : i64', encoded_path
            )
        )
        assert owner == definition and path in expected and path not in seen, effects
        assert kind == expected[path][0], (kind, path, expected[path])
        seen.add(path)
    assert seen == expected.keys()
    positions = [
        (kind, int(line), int(column))
        for kind, line, column in re.findall(
            r'\["(ac.expect|ac.observe)", \[[^\]]*\], array<i64: (\d+), (\d+)[,>]',
            body,
        )
    ]
    assert sorted(positions) == sorted(
        ("ac.expect" if kind == "assert" else "ac.observe", line, column)
        for kind, line, column in expected.values()
    ), positions


def verify_callback_projections(body, text, name):
    attributes = sorted(
        (
            node
            for callback in ast.walk(ast.parse(text))
            if isinstance(callback, ast.Lambda)
            for node in ast.walk(callback.body)
            if isinstance(node, ast.Attribute)
        ),
        key=lambda node: (node.lineno, node.col_offset),
    )
    map_regions = re.finditer(
        r'^(?P<indent> +)(?P<value>%[\w]+) = "ac.table.map"'
        r"\((?P<operands>[^)]*)\)[^\n]*\(\{\n"
        r"(?P<region>.*?)^(?P=indent)\}\) :",
        body,
        re.MULTILINE | re.DOTALL,
    )
    projection_pattern = r'(%[\w]+) = ac\.struct\.get (%[\w]+)\["([\w]+)"\]'
    projections = []
    for match in map_regions:
        region = match["region"]
        fields = re.findall(projection_pattern, region)
        if not fields:
            continue
        assert len(fields) == 1, (name, region)
        result, receiver, field = fields[0]
        assert re.search(
            rf'^ *\^bb\d+\([^\n]*{re.escape(receiver)}: !ac\.struct<"[^"]+\.Entry">',
            region,
            re.MULTILINE,
        ), (name, region)
        if name == "capture-sparse":
            assert match["operands"] == "%arg0, %arg1", (name, match["operands"])
            capture = re.search(
                r'\^bb\d+\([^\n]*\.Entry">, (%[\w]+): !ac\.bits<1>\)',
                region,
            )
            assert capture, (name, region)
            conjunction = re.search(
                rf'(%[\w]+) = "ac\.bits\.binary"\({re.escape(result)}, '
                rf'{re.escape(capture[1])}\) <\{{opcode = "and"\}}>',
                region,
            )
            assert conjunction and f'"ac.yield"({conjunction[1]})' in region, (
                name,
                region,
            )
        else:
            assert len(match["operands"].split(",")) == 1, (name, match["operands"])
            assert f'"ac.yield"({result})' in region, (name, region)
        projections.append((field, match["value"], match["operands"]))
    assert len(projections) == len(re.findall(projection_pattern, body)), name
    assert [field for field, _, _ in projections] == [
        attribute.attr for attribute in attributes
    ], (name, projections)
    assert len({value for _, value, _ in projections}) == len(attributes), name
    return [
        {
            "source_line": attribute.lineno,
            "source_column": attribute.col_offset + 1,
            "field": field,
            "acir_map_result": value,
            "acir_map_operands": operands,
        }
        for attribute, (field, value, operands) in zip(
            attributes, projections, strict=True
        )
    ]


child, parent = root / "child", root / "parent"
if args.method_checks:
    compile_unit("source_interface_child.py", child)
    compile_unit("source_interface_parent.py", parent, [child])
    for unit in (child, parent):
        header = verify_pair(unit)
        assert "ac.source.module @" not in header
        assert 'ac.source.unit_kind = "interface"' in header

if args.helper_checks:
    provider_text = """import pycircuit as ac
@ac.struct
class Pair:
    left: ac.u8
    right: ac.u8
def bump(value: ac.u8) -> ac.u8:
    result: ac.u8 = value + 1
    return result
def chain(value: ac.u8) -> ac.u8:
    saved = bump(value)
    return bump(saved)
def swap(value: Pair) -> Pair:
    rebuilt = Pair(left=value.right, right=value.left)
    return rebuilt
def consume(value: ac.u8) -> None:
    temporary: ac.u8 = value + 1
    return
"""
    consumer_text = """import pycircuit as ac
from interfaces.helper_provider import bump, chain, swap, consume, Pair
@ac.module
def Consumer(left: ac.u8, right: ac.u8) -> Pair:
    snapshot = left + 1
    def captured(value: ac.u8) -> ac.u8:
        return value ^ snapshot
    snapshot = right + 1
    consume(left)
    return swap(Pair(left=chain(left), right=captured(right)))
"""
    stages = root / "helper-publication"
    stages.mkdir()
    retained = scratch / "helper-publication-artifacts"
    retained.mkdir(exist_ok=True)
    snapshots = retained / "sources"
    snapshots.mkdir(exist_ok=True)
    provider_source = source / "helper_provider.py"
    consumer_source = source / "helper_consumer.py"
    for path, text in (
        (provider_source, provider_text),
        (consumer_source, consumer_text),
    ):
        path.write_text(text)
        (snapshots / path.name).write_text(text)
    provider_unit, consumer_unit = stages / "provider", stages / "consumer"
    compile_unit(provider_source.name, provider_unit)
    provider_body = payload(provider_unit, "body").read_text()
    assert '"ac.module"(' not in provider_body and "func.func" in provider_body
    provider_source.unlink()
    compile_unit(consumer_source.name, consumer_unit, [provider_unit])
    assert not provider_source.exists()
    for unit in (provider_unit, consumer_unit):
        header = verify_pair(unit)
        assert "func.func" in header
        assert 'ac.helper_kind = "value"' in header
        assert "ac.capture_types" in header
    final = stages / "final.ac"
    cli(
        "link",
        provider_unit,
        consumer_unit,
        "--top",
        "interfaces.helper_consumer.Consumer",
        "-o",
        final,
    )
    final_text = final.read_text()
    assert "func.func" not in final_text and "func.call" not in final_text, final_text
    emitted = {}
    for target in ("cpp", "verilog"):
        output = stages / target
        cli("emit", final, "--target", target, "-o", output)
        emitted[target] = snapshot(output)
    protected_unit, protected_final = snapshot(consumer_unit), final.read_bytes()
    negatives = {
        "missing-provider": (consumer_text, []),
        "wrong-helper-kind": (
            consumer_text.replace("chain(left)", "chain(True)"),
            [provider_unit],
        ),
        "wrong-nominal": (
            consumer_text.replace(
                "swap(Pair(left=chain(left), right=captured(right)))", "swap(left)"
            ),
            [provider_unit],
        ),
        "none-as-value": (
            consumer_text.replace("chain(left)", "consume(left)"),
            [provider_unit],
        ),
    }
    for name, (text, imports) in negatives.items():
        consumer_source.write_text(text)
        absent = stages / ("invalid-" + name)
        compile_unit(consumer_source.name, absent, imports, accepted=False)
        assert not absent.exists(), name
        compile_unit(
            consumer_source.name, consumer_unit, imports, replace=True, accepted=False
        )
        assert snapshot(consumer_unit) == protected_unit, name
        assert final.read_bytes() == protected_final, name
        assert all(
            snapshot(stages / target) == expected
            for target, expected in emitted.items()
        ), name
    consumer_source.write_text(consumer_text)
    destination = retained / "stages"
    if destination.exists():
        shutil.rmtree(destination)
    shutil.copytree(stages, destination)
    (scratch / "helper-publication-receipt.json").write_text(
        json.dumps(
            {
                "scope": "ordinary helper-only provider, unavailable provider Python, consumer source publication/link/dual emit",
                "provider_python_unavailable": not provider_source.exists(),
                "artifact_sha256": {
                    path.relative_to(retained)
                    .as_posix(): hashlib.sha256(path.read_bytes())
                    .hexdigest()
                    for path in sorted(retained.rglob("*"))
                    if path.is_file()
                },
                "tools": {
                    str(Path(tool).resolve()): hashlib.sha256(
                        Path(tool).read_bytes()
                    ).hexdigest()
                    for tool in (
                        args.source_compiler,
                        args.linker,
                        args.emitter,
                        args.optimizer,
                    )
                },
                "managed_publications_preserved": True,
            },
            indent=2,
        )
        + "\n"
    )
    print("Ordinary helper publication checks passed")
    sys.exit(0)

if args.method_checks:
    provider_text = """import pycircuit as ac
from typing import Annotated
@ac.struct
class Packet:
    value: ac.u8
@ac.module
def Counter():
    count: ac.u8 = 0
    @ac.method
    def read() -> ac.u8:
        return count
    @ac.method
    def add(delta: ac.u8) -> ac.u8:
        before = count
        assert before == count
        ac.log("info", "add", "before", before, delta)
        assert before == count, ""
        ac.log("debug", "literal", "fixed")
        count = count + delta
        ac.report("count", count)
        return count
    @ac.method
    def chain(delta: ac.u8) -> ac.u8:
        saved = add(delta)
        return add(saved)
    @ac.method
    def boolean(value: bool) -> bool:
        return value
    @ac.method
    def integer(value: Annotated[int, range(1 << 1)]) -> Annotated[int, range(1 << 1)]:
        return value
    @ac.method
    def fixed(value: ac.u1) -> ac.u1:
        return value
    @ac.method
    def packet(value: Packet) -> Packet:
        return value
    @ac.method(guard=lambda allow: allow)
    def guarded(allow: bool) -> None:
        count = count
    @ac.rule
    def inspect() -> None:
        saved = count
"""
    relay_text = """import pycircuit as ac
from typing import Annotated
from interfaces.method_provider import Counter, Packet
@ac.module
def Relay():
    left = Counter()
    alias = left
    right = Counter()
    @ac.method
    def chain(delta: ac.u8) -> ac.u8:
        before = alias.read()
        saved = left.chain(delta)
        return right.add(saved)
    @ac.method
    def boolean(value: bool) -> bool:
        return left.boolean(value)
    @ac.method
    def integer(value: Annotated[int, range(1 << 1)]) -> Annotated[int, range(1 << 1)]:
        return left.integer(value)
    @ac.method
    def fixed(value: ac.u1) -> ac.u1:
        return left.fixed(value)
    @ac.method
    def packet(value: Packet) -> Packet:
        return left.packet(value)
    @ac.method
    def guarded(allow: bool) -> None:
        alias.guarded(allow)
"""
    consumer_text = """import pycircuit as ac
from typing import Annotated
from interfaces.method_provider import Counter, Packet
from interfaces.method_relay import Relay
@ac.struct
class Result:
    before: ac.u8
    after: ac.u8
    fixed: ac.u1
    packet: Packet
@ac.module
def Consumer(delta: ac.u8, permitted: bool, logical: Annotated[int, range(1 << 1)], fixed: ac.u1, payload: Packet) -> Result:
    owner = Relay()
    other = Counter()
    alias = owner
    @ac.rule
    def work() -> Result:
        owner.guarded(True)
        before = alias.chain(delta)
        after = owner.chain(before)
        unused = other.add(delta)
        flag = owner.boolean(permitted)
        number = owner.integer(logical)
        bit = owner.fixed(fixed)
        packet = owner.packet(payload)
        return Result(before=before, after=after, fixed=bit, packet=packet)
    return work
"""
    state_plan_text = """import pycircuit as ac
@ac.module
def StatePlan():
    count: ac.u8 = 0
    @ac.method
    def instrument(delta: ac.u8) -> ac.u8:
        before = count
        assert before == count
        ac.report("before", before)
        count = count + delta
        ac.log("info", "after", count, before, count)
        return count
    @ac.rule
    def run() -> None:
        unused = instrument(1)
"""
    execution_text = """import pycircuit as ac
from interfaces.method_provider import Counter
@ac.system
def MethodEffectsSystem():
    owner = Counter()
    @ac.rule
    def drive() -> None:
        unused = owner.add(1)
"""
    archive = root / "method-publication"
    archive.mkdir()
    retained = scratch / ("method-" + args.method_checks + "-artifacts")
    retained.mkdir(exist_ok=True)
    source_snapshots = retained / "sources"
    source_snapshots.mkdir(exist_ok=True)
    provider_source = source / "method_provider.py"
    relay_source = source / "method_relay.py"
    consumer_source = source / "method_consumer.py"
    state_plan_source = source / "method_state_plan.py"
    execution_source = source / "method_execution.py"
    for path, text in (
        (provider_source, provider_text),
        (relay_source, relay_text),
        (consumer_source, consumer_text),
        (state_plan_source, state_plan_text),
        (execution_source, execution_text),
    ):
        path.write_text(text)
        # This evidence copy is outside the declared --source-root. It cannot
        # satisfy a provider Python read after the active source is removed.
        (source_snapshots / path.name).write_text(text)
    for name in ("source_interface_child.py", "source_interface_parent.py"):
        shutil.copyfile(source / name, source_snapshots / name)
    provider_unit, relay_unit, consumer_unit = (
        archive / "provider",
        archive / "relay",
        archive / "consumer",
    )
    state_plan_unit = archive / "state-plan"
    execution_unit = archive / "execution"
    compile_unit(provider_source.name, provider_unit)
    provider_source.unlink()
    compile_unit(execution_source.name, execution_unit, [provider_unit])
    compile_unit(relay_source.name, relay_unit, [provider_unit])
    relay_source.unlink()
    compile_unit(consumer_source.name, consumer_unit, [provider_unit, relay_unit])
    compile_unit(state_plan_source.name, state_plan_unit)
    state_plan_source.unlink()
    assert not provider_source.exists() and not relay_source.exists()
    state_plan_before = snapshot(state_plan_unit)
    verify_pair(state_plan_unit)
    state_plan_gfir = archive / "state-plan-gfir"
    cli(
        "link",
        state_plan_unit,
        "--top",
        "interfaces.method_state_plan.StatePlan",
        "--target",
        "gfir",
        "-o",
        state_plan_gfir,
    )
    assert snapshot(state_plan_unit) == state_plan_before
    state_plan = (state_plan_gfir / "design.gfir.mlir").read_text()
    plan = re.search(
        r"gfir\.method @instrument\([^\n]+\{\n(.*?)^    }",
        state_plan,
        re.MULTILINE | re.DOTALL,
    )
    assert plan, state_plan
    before_write, after_write = plan[1].split("gfir.write @count, ")
    snapshot_read = re.search(r"(%[\w]+) = gfir\.read @count", before_write)
    assert snapshot_read, before_write
    assert f"gfir.effect report({snapshot_read[1]})" in before_write
    log = re.search(r"gfir\.effect log\((%[\w]+), (%[\w]+), (%[\w]+)\)", after_write)
    assert log and log[2] == snapshot_read[1], after_write
    assert all(
        f"{value} = gfir.read @count" in after_write for value in (log[1], log[3])
    )
    state_plan_body = payload(state_plan_unit, "body").read_text()
    verify_effect_sources(
        state_plan_body, state_plan_text, "interfaces.method_state_plan.StatePlan"
    )
    for unit in (provider_unit, relay_unit, consumer_unit, execution_unit):
        header = verify_pair(unit)
        assert "ac.source.module.import" in header and "ac.source.rule @" not in header
    provider_header = payload(provider_unit, "interface").read_text()
    for name in ("boolean", "integer"):
        assert (
            f'argument_kinds = {{"0" = "{name}"}}, argument_names = ["value"], '
            f'guard = false, name = "{name}", result_kinds = {{"0" = "{name}"}}, '
            "type = (!ac.bits<1>) -> !ac.bits<1>"
        ) in provider_header, provider_header
    assert 'name = "fixed", type = (!ac.bits<1>) -> !ac.bits<1>' in provider_header
    nominal = '!ac.struct<"interfaces.method_provider.Packet">'
    assert f'name = "packet", type = ({nominal}) -> {nominal}' in provider_header
    assert "ac.check_id" not in provider_header
    assert "ac.observation_id" not in provider_header
    provider_body = payload(provider_unit, "body").read_text()
    verify_effect_sources(
        provider_body, provider_text, "interfaces.method_provider.Counter"
    )
    assert "ac.check_id" not in provider_body
    assert "ac.observation_id" not in provider_body
    consumer_body = payload(consumer_unit, "body").read_text()
    relay_body = payload(relay_unit, "body").read_text()
    assert consumer_body.count("ac.source.instance ") == 2
    assert relay_body.count("ac.source.instance ") == 2
    assert "ac.source.call " in consumer_body and "ac.source.rule @" in consumer_body

    # Retain a separately linked ordinary program as the publication control.
    control_final = archive / "control.ac"
    cli(
        "link",
        child,
        parent,
        "--top",
        "interfaces.source_interface_parent.Parent",
        "-o",
        control_final,
    )
    control_before = control_final.read_bytes()
    method_gfir = archive / "method-gfir"
    final = archive / "method-final.ac"
    # Publish and reload the smaller Method System. The broader graph is
    # retained independently for source publication and admission.
    cli(
        "link",
        provider_unit,
        execution_unit,
        "--top",
        "interfaces.method_execution.MethodEffectsSystem",
        "--target",
        "gfir",
        "-o",
        method_gfir,
    )
    saved = snapshot(method_gfir)
    cli("link", "--from-gfir", method_gfir, "--target", "final", "-o", final)
    assert snapshot(method_gfir) == saved
    assert control_final.read_bytes() == control_before
    before_final = final.read_bytes()
    assert b"gfir.rule" in saved["design.gfir.mlir"]
    assert b"ac.sampled_admission" in before_final
    assert b"ac.observation_id" in before_final and b"ac.check_id" in before_final
    emitted = {}
    for target in ("cpp", "verilog"):
        output = archive / target
        cli("emit", final, "--target", target, "-o", output)
        emitted[target] = snapshot(output)
    assert final.read_bytes() == before_final
    assert control_final.read_bytes() == control_before

    if args.method_checks == "admission":
        before_unit = snapshot(consumer_unit)
        missing = compile_unit(
            consumer_source.name,
            archive / "missing-provider",
            [relay_unit],
            accepted=False,
        )
        assert any(
            word in missing.stderr.lower()
            for word in ("dependency", "provider", "interface")
        ), missing.stderr
        assert not (archive / "missing-provider").exists()
        # A dynamic Method guard now gates the enclosing value-returning Rule.
        # Preserve the original source case as positive publication coverage;
        # the compiler must route its implicit output validity through link and
        # both emitters, with the previously published control artifacts intact.
        guarded_text = consumer_text.replace(
            "        before = alias.chain(delta)",
            "        owner.guarded(permitted)\n        before = alias.chain(delta)",
        )
        assert guarded_text != consumer_text
        consumer_source.write_text(guarded_text)
        guarded_unit = archive / "guarded-valued-rule"
        compile_unit(consumer_source.name, guarded_unit, [provider_unit, relay_unit])
        verify_pair(guarded_unit)
        # The broad publication graph above deliberately repeats named reports
        # on one owner; MethodEffectsSystem separately covers instrumentation.
        # Use the same published owner for a hardware value and guarded proposal.
        guarded_source = source / "guarded_value.py"
        guarded_source.write_text(
            """import pycircuit as ac
from interfaces.method_provider import Counter
@ac.module
def GuardedValue(delta: ac.u8, permitted: bool) -> ac.u8:
    owner = Counter()
    @ac.rule
    def work() -> ac.u8:
        owner.guarded(permitted)
        return owner.read() + delta
    return work
"""
        )
        guarded_execution = archive / "guarded-value-execution"
        compile_unit(guarded_source.name, guarded_execution, [provider_unit])
        guarded_final = archive / "guarded-valued-rule.ac"
        cli(
            "link",
            provider_unit,
            guarded_execution,
            "--top",
            "interfaces.guarded_value.GuardedValue",
            "-o",
            guarded_final,
        )
        guarded_body = guarded_final.read_text()
        assert "ac.output_validity" in guarded_body
        assert "ac.sampled_admission" in guarded_body
        assert '"ac.method.call"' not in guarded_body
        for target in ("cpp", "verilog"):
            cli(
                "emit",
                guarded_final,
                "--target",
                target,
                "-o",
                archive / ("guarded-valued-" + target),
            )
        assert snapshot(consumer_unit) == before_unit
        assert final.read_bytes() == before_final
        assert all(
            snapshot(archive / target) == expected
            for target, expected in emitted.items()
        )
        consumer_source.write_text(consumer_text)
        cases = {
            "unknown-method": consumer_text.replace(
                "alias.chain(delta)", "alias.missing(delta)"
            ),
            "arity": consumer_text.replace(
                "alias.chain(delta)", "alias.chain(delta, delta)"
            ),
            "integer-is-not-boolean": consumer_text.replace(
                "owner.boolean(permitted)", "owner.boolean(logical)"
            ),
            "boolean-is-not-integer": consumer_text.replace(
                "owner.integer(logical)", "owner.integer(permitted)"
            ),
            "fixed-is-not-logical-integer": consumer_text.replace(
                "owner.integer(logical)", "owner.integer(fixed)"
            ),
            "fixed-is-not-boolean": consumer_text.replace(
                "owner.boolean(permitted)", "owner.boolean(fixed)"
            ),
            "boolean-result-is-not-integer": consumer_text.replace(
                "owner.integer(logical)", "owner.integer(owner.boolean(permitted))"
            ),
            "integer-result-is-not-boolean": consumer_text.replace(
                "owner.boolean(permitted)", "owner.boolean(owner.integer(logical))"
            ),
            "fixed-width": consumer_text.replace(
                "owner.fixed(fixed)", "owner.fixed(delta)"
            ),
            "fixed-width-integer-constant": consumer_text.replace(
                "other.add(delta)", "other.add(256)"
            ),
            "fixed-width-captured-integer": consumer_text.replace(
                "    owner = Relay()", "    too_large = 256\n    owner = Relay()"
            ).replace("other.add(delta)", "other.add(too_large)"),
            "logical-integer-interval": consumer_text.replace(
                "owner.integer(logical)", "owner.integer(2)"
            ),
            "nominal": consumer_text.replace(
                "@ac.module\ndef Consumer",
                "@ac.struct\nclass Other:\n    value: ac.u8\n@ac.module\ndef Consumer",
            ).replace("owner.packet(payload)", "owner.packet(Other(value=delta))"),
        }
        for name, text in cases.items():
            assert text != consumer_text, name
            consumer_source.write_text(text)
            absent = archive / ("invalid-" + name)
            fresh = compile_unit(
                consumer_source.name,
                absent,
                [provider_unit, relay_unit],
                accepted=False,
            )
            assert not absent.exists(), name
            replacement = compile_unit(
                consumer_source.name,
                consumer_unit,
                [provider_unit, relay_unit],
                replace=True,
                accepted=False,
            )
            if name in (
                "boolean-result-is-not-integer",
                "integer-result-is-not-boolean",
            ):
                expected_kind = (
                    "Integer" if name == "boolean-result-is-not-integer" else "Boolean"
                )
                diagnostic = (
                    "binding boundary requires declared "
                    + expected_kind
                    + " source kind"
                )
                assert diagnostic in fresh.stderr, fresh.stderr
                assert diagnostic in replacement.stderr, replacement.stderr
            assert snapshot(consumer_unit) == before_unit, name
            assert final.read_bytes() == before_final, name
            assert all(
                snapshot(archive / target) == expected
                for target, expected in emitted.items()
            ), name
        consumer_source.write_text(consumer_text)
    # Keep complete actual publication and extraction artifacts beyond the
    # TemporaryDirectory lifetime. Tests do not read these evidence copies.
    stages = retained / "stages"
    if stages.exists():
        shutil.rmtree(stages)
    shutil.copytree(archive, stages)
    controls = retained / "controls"
    if controls.exists():
        shutil.rmtree(controls)
    controls.mkdir()
    for unit in (child, parent):
        shutil.copytree(unit, controls / unit.name)
    (scratch / ("method-" + args.method_checks + "-receipt.json")).write_text(
        json.dumps(
            {
                "scope": "source publication and header authority plus bounded cross-source Method System effect materialization, actual stage retention and dual emission",
                "provider_python_unavailable": not provider_source.exists(),
                "relay_python_unavailable": not relay_source.exists(),
                "units": {
                    unit.name: hashlib.sha256(
                        payload(unit, "interface").read_bytes()
                    ).hexdigest()
                    for unit in (provider_unit, relay_unit, consumer_unit)
                },
                "managed_hardware_outputs_preserved": True,
                "structured_stages": {
                    "gfir": hashlib.sha256(saved["design.gfir.mlir"]).hexdigest(),
                    "final": hashlib.sha256(final.read_bytes()).hexdigest(),
                },
                "mode": args.method_checks,
                "artifacts": str(retained),
                "artifact_sha256": {
                    path.relative_to(retained)
                    .as_posix(): hashlib.sha256(path.read_bytes())
                    .hexdigest()
                    for path in sorted(retained.rglob("*"))
                    if path.is_file()
                },
                "tools": {
                    str(Path(tool).resolve()): hashlib.sha256(
                        Path(tool).read_bytes()
                    ).hexdigest()
                    for tool in (
                        args.source_compiler,
                        args.linker,
                        args.emitter,
                        args.optimizer,
                    )
                },
            },
            indent=2,
        )
        + "\n"
    )
    print("Method " + args.method_checks + " checks passed")
    sys.exit(0)

if args.query_checks:
    sys.path.insert(0, str(repo / "python"))
    sys.path.insert(0, str(fixtures / "table-queries"))
    from pycircuit._source_capture import _capture_source_file
    from pycircuit._source_transport import _emit_source_transport
    from table_query_admission import (
        CONTROL,
        admission_cases,
        resource_cases,
        structure_cases,
        syntax_cases,
    )

    receipts = []
    archive = root / ("query-" + args.query_checks)
    archive.mkdir(exist_ok=True)
    if args.query_checks == "syntax":
        positives, negatives = syntax_cases()
        # Capture transports ordinary lambda parameter lists independently of a
        # typed receiver. first/argmin/map enforce their arity during compile.
        for name in ("zero-args", "two-args"):
            positives[name] = negatives.pop(name)
        positives["multi-input-map"] = positives["ordinary"].replace(
            "entries.first(where=lambda row: predicate(state))",
            "entries.map(lambda lane, other: lane, entries)",
        )
        for accepted, cases in ((True, positives), (False, negatives)):
            for name, text in cases.items():
                filename = "query_" + name.replace("-", "_") + ".py"
                path = source / filename
                path.write_text(text)
                capture = archive / (name + ".capture.mlir")
                capture.write_text(
                    _emit_source_transport(
                        _capture_source_file(path, source_root=source)
                    )
                )
                before = capture.read_bytes()
                output = archive / (name + ".analyzed.mlir")
                result = run(
                    [args.optimizer, capture, "--ac-analyze-rule-writes", "-o", output],
                    accepted,
                )
                assert capture.read_bytes() == before
                if accepted:
                    assert (
                        "overlapping writer pairs" not in result.stderr
                    ), result.stderr
                else:
                    assert (
                        "Lambda" in result.stderr or "captured" in result.stderr
                    ), result.stderr
                    assert not output.exists()
                receipts.append(
                    {
                        "case": name,
                        "accepted": accepted,
                        "capture_sha256": hashlib.sha256(before).hexdigest(),
                    }
                )
    else:
        path = source / "query_control.py"
        path.write_text(CONTROL)
        unit = archive / "control-unit"
        compile_unit(path.name, unit)
        final = archive / "control.ac"
        cli("link", unit, "--top", "interfaces.query_control.Top", "-o", final)
        protected_outputs = {}
        for target in ("cpp", "verilog"):
            output = archive / target
            cli("emit", final, "--target", target, "-o", output)
            protected_outputs[target] = snapshot(output)
        before_unit, before_final = snapshot(unit), final.read_bytes()
        cases = (
            admission_cases() if args.query_checks == "admission" else resource_cases()
        )
        if args.query_checks == "admission":
            original = "entries.first(where=lambda row: row.valid)"
            for label, predicate, key in (
                ("zero", "lambda: True", "lambda: 0"),
                ("two", "lambda row, other: row.valid", "lambda row, other: row.key"),
                ("default", "lambda row=0: row.valid", "lambda row=0: row.key"),
                ("varargs", "lambda *row: True", "lambda *row: 0"),
            ):
                cases["typed-first-" + label] = CONTROL.replace(
                    original, f"entries.first(where={predicate})"
                )
                cases["typed-argmin-where-" + label] = CONTROL.replace(
                    original,
                    f"entries.argmin(where={predicate}, key=lambda row: row.key)",
                )
                cases["typed-argmin-key-" + label] = CONTROL.replace(
                    original, f"entries.argmin(where=lambda row: row.valid, key={key})"
                )
            map_control = CONTROL.replace(
                "class Result:\n    index: ac.u3\n    valid: ac.u1",
                "class Result:\n    value: ac.table[3, Entry]",
            ).replace(
                "    index, valid = "
                + original
                + "\n    return Result(index=index, valid=valid)",
                "    return Result(value=entries.map(lambda row: row))",
            )
            for label, call in (
                ("zero", "entries.map(lambda: 0)"),
                ("two", "entries.map(lambda row, other: row)"),
                ("missing-zip-parameter", "entries.map(lambda row: row, entries)"),
            ):
                cases["typed-map-" + label] = map_control.replace(
                    "entries.map(lambda row: row)", call
                )
        for name, text in cases.items():
            path.write_text(text)
            (archive / (name + ".py")).write_text(text)
            absent = archive / ("invalid-" + name)
            result = compile_unit(path.name, absent, accepted=False)
            assert not absent.exists()
            if args.query_checks == "resources":
                assert "budget" in result.stderr.lower(), result.stderr
            if name.startswith("typed-"):
                assert (
                    "Lambda" in result.stderr or "captured" in result.stderr
                ), result.stderr
            compile_unit(path.name, unit, replace=True, accepted=False)
            assert snapshot(unit) == before_unit and final.read_bytes() == before_final
            assert all(
                snapshot(archive / target) == expected
                for target, expected in protected_outputs.items()
            )
            receipts.append(
                {
                    "case": name,
                    "fresh_exit_status": 1,
                    "replacement_exit_status": 1,
                    "publication_unchanged": True,
                    "source_sha256": hashlib.sha256(text.encode()).hexdigest(),
                }
            )
        if args.query_checks == "resources":
            for name, text in structure_cases().items():
                path.write_text(text)
                output = archive / ("structure-" + name)
                compile_unit(path.name, output)
                verify_pair(output)
                body = payload(output, "body").read_text()
                witness = verify_callback_projections(body, text, name)
                receipts.append(
                    {
                        "case": name,
                        "structure": "one distinct Source ACIR Table map projection per Python callback in source order",
                        "callback_witnesses": witness,
                        "body_sha256": hashlib.sha256(body.encode()).hexdigest(),
                    }
                )
    (archive / "receipt.json").write_text(
        json.dumps(
            {
                "scope": args.query_checks,
                "cases": receipts,
                "source_profile": (
                    "AST/scope only"
                    if args.query_checks == "syntax"
                    else "public compile/link/emit protected query publication"
                ),
                "tools": {
                    str(Path(tool).resolve()): hashlib.sha256(
                        Path(tool).read_bytes()
                    ).hexdigest()
                    for tool in (
                        args.source_compiler,
                        args.linker,
                        args.emitter,
                        args.optimizer,
                    )
                },
            },
            indent=2,
        )
        + "\n"
    )
    print(
        "Table query " + args.query_checks + " checks passed"
    )  # noqa: T201 - standalone gate evidence
    sys.exit(0)
