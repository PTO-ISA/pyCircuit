"""Transaction invariant checks on published GFIR."""

from __future__ import annotations

import hashlib
import json
import re
import shutil
import subprocess
from pathlib import Path

import pytest
from test_public_emit import _cli, _environment, _native

pytestmark = pytest.mark.system


@pytest.mark.parametrize(
    ("dialect", "verification", "stage"),
    [
        ("gfir", "--gfir-verify", "GFIR"),
        ("ac", "--ac-verify-hardware", "final HWIR"),
    ],
)
def test_nested_source_operation_is_rejected_at_later_stages(
    tmp_path: Path, dialect: str, verification: str, stage: str
) -> None:
    artifact = tmp_path / "design.mlir"
    artifact.write_text(
        f"""
!bit = !ac.bits<1>
!record = !ac.struct<"BoundaryRecord">
module {{
  ac.struct "BoundaryRecord" fields [{{name = "value", type = !bit}}]
  "{dialect}.module"() ({{
  ^bb0(%record: !record, %value: !bit):
    %updated = "ac.source.struct.set"(%record, %value) {{fields = ["value"]}} : (!record, !bit) -> !record
    "{dialect}.yield"(%updated) : (!record) -> ()
  }}) {{sym_name = "boundary.Top", source_owner = {{package = "boundary", path = "top.py"}},
        parameters = [], type_parameters = [], input_names = ["record", "value"],
        output_names = ["result"], function_type = (!record, !bit) -> !record}} : () -> ()
}}
""",
        encoding="utf-8",
    )
    environment = _environment()
    process = subprocess.run(
        [environment["PYCIRCUIT_OPT"], str(artifact), verification],
        env=environment,
        capture_output=True,
        text=True,
    )
    assert process.returncode != 0
    assert f"ACIR source operation cannot appear in {stage}" in process.stderr


def test_handwritten_acir_control_and_resource_assembly_round_trips(
    tmp_path: Path,
) -> None:
    source = Path(__file__).parent / "fixtures" / "source_acir_constructs.acir"
    environment = _environment()
    canonical = tmp_path / "canonical.acir"
    repeated = tmp_path / "repeated.acir"
    for input_file, output in ((source, canonical), (canonical, repeated)):
        process = subprocess.run(
            [environment["PYCIRCUIT_OPT"], str(input_file), "-o", str(output)],
            env=environment,
            capture_output=True,
            text=True,
        )
        assert process.returncode == 0, process.stderr

    text = canonical.read_text(encoding="utf-8")
    for operation in (
        "ac.source.queue",
        "ac.source.memory",
        "ac.source.match",
        "ac.source.loop",
        "ac.source.struct.set",
        "ac.source.table.set",
        "ac.source.guard",
        "ac.source.effect",
    ):
        assert operation in text
    assert repeated.read_bytes() == canonical.read_bytes()


SOURCE = """import pycircuit as ac
from pycircuit import dff


@ac.module
def Counter() -> ac.u8:
    count: ac.u8 = 0

    @ac.method
    def step(delta: ac.u8) -> ac.u8:
        count = count + delta
        return count

    return count


@ac.module
def Other() -> ac.u8:
    data: ac.u8 = 0

    @ac.method
    def read() -> ac.u8:
        return data

    return data


@ac.module
def Top(enable: bool, incoming: ac.u8) -> tuple[ac.u8, ac.u8, ac.u8]:
    current: ac.u8 = 0
    child = Counter()
    other = Other()

    @ac.rule
    def update() -> None:
        if enable:
            current = incoming

    @ac.rule
    def invoke() -> ac.u8:
        return child.step(incoming)

    return invoke, other, current


@ac.module
def Clocked(clock: ac.u1, reset: ac.u1, incoming: ac.u8) -> ac.u8:
    register = dff(T=ac.u8)
    register(clk=clock, rst=reset, d=incoming, init=0)
    return register.q
"""


@pytest.fixture(scope="module")
def transaction_packages(tmp_path_factory: pytest.TempPathFactory) -> dict[str, Path]:
    workspace = tmp_path_factory.mktemp("transaction-surface")
    source = workspace / "design.py"
    source.write_text(SOURCE, encoding="utf-8")
    unit = workspace / "unit"
    _cli(
        "compile",
        "-c",
        str(source),
        "--source-root",
        str(workspace),
        "--package-prefix",
        "surface",
        "-o",
        str(unit),
    )
    packages = {}
    for top in ("Top", "Clocked"):
        package = workspace / (top + "-gfir")
        _cli(
            "link",
            "--target",
            "gfir",
            str(unit),
            "--top",
            "surface.design." + top,
            "-o",
            str(package),
        )
        _cli(
            "link",
            "--from-gfir",
            str(package),
            "--target",
            "final",
            "-o",
            str(workspace / (top + ".ac")),
        )
        packages[top] = package
    return packages


def _reject(tmp_path: Path, original: Path, assembly: str, diagnostic: str) -> None:
    package = tmp_path / "gfir"
    shutil.copytree(original, package)
    design = package / "design.gfir.mlir"
    design.write_text(assembly, encoding="utf-8")
    manifest = package / "gfir.json"
    receipt = json.loads(manifest.read_text(encoding="utf-8"))
    receipt["design"]["sha256"] = hashlib.sha256(design.read_bytes()).hexdigest()
    manifest.write_text(json.dumps(receipt), encoding="utf-8")
    final = tmp_path / "invalid.ac"
    rejected = _cli(
        "link",
        "--from-gfir",
        str(package),
        "--target",
        "final",
        "-o",
        str(final),
        expected=1,
    )
    assert diagnostic in rejected.stderr
    assert not final.exists()


@pytest.mark.parametrize(
    "case, diagnostic",
    [
        ("missing-state", "state must resolve to a local variable"),
        ("missing-write", "state must resolve to a local variable"),
        ("foreign-write", "state must resolve to a local variable"),
        ("write-symbol-type", 'property conversion: "current"'),
        ("scalar-selector", "indexed state write requires Table"),
        ("wide-predicate", "condition requires one bit"),
        ("dynamic-initializer", "initializer requires a closed constant"),
        ("wrong-method-owner", "Method on the actual receiver"),
    ],
)
def test_saved_transaction_surface_rejects_invalid_bindings(
    tmp_path: Path, transaction_packages: dict[str, Path], case: str, diagnostic: str
) -> None:
    package = transaction_packages["Top"]
    assembly = (package / "design.gfir.mlir").read_text(encoding="utf-8")
    write = re.search(r"gfir\.write @current, (%\w+) : !ac\.bits<8>", assembly)
    inputs = re.search(
        r"gfir\.module @surface\.design\.Top\(%\w+: !ac\.bits<1>, (%\w+): !ac\.bits<8>\)",
        assembly,
    )
    assert write and inputs
    data_in_rule = write[1]
    data_in_graph = inputs[1]
    other = re.search(r"gfir\.instance (@\w+) of @surface\.design\.Other\b", assembly)
    assert other
    changes = {
        "missing-state": (r"gfir\.read @current :", "gfir.read @missing :"),
        "missing-write": (r"gfir\.write @current,", "gfir.write @missing,"),
        # @data exists in the linked Other Module and has the same Bits width.
        "foreign-write": (r"gfir\.write @current,", "gfir.write @data,"),
        "write-symbol-type": (
            re.escape(write[0]),
            f'"gfir.write"({data_in_rule}) <{{state = "current"}}> : (!ac.bits<8>) -> ()',
        ),
        "scalar-selector": (
            re.escape(write[0]),
            f"gfir.write @current[{data_in_rule} : !ac.bits<8>], "
            f"{data_in_rule} : !ac.bits<8>",
        ),
        "wide-predicate": (
            r"gfir\.if %\w+(?P<attrs> \{[^}\n]*\})? : !ac\.bits<1>",
            rf"gfir.if {data_in_rule}\g<attrs> : !ac.bits<8>",
        ),
        "dynamic-initializer": (
            r"gfir\.var @current init %\w+",
            f"gfir.var @current init {data_in_graph}",
        ),
        "wrong-method-owner": (
            r'gfir\.call @\w+\["step"\]',
            f'gfir.call {other[1]}["step"]',
        ),
    }
    pattern, replacement = changes[case]
    assembly, count = re.subn(pattern, replacement, assembly)
    assert count == 1
    _reject(tmp_path, package, assembly, diagnostic)


def test_saved_transaction_surface_rejects_a_wide_register_clock(
    tmp_path: Path, transaction_packages: dict[str, Path]
) -> None:
    package = transaction_packages["Clocked"]
    assembly = (package / "design.gfir.mlir").read_text(encoding="utf-8")
    # Use the register's existing word operand in its clock position.
    assembly, count = re.subn(
        r'("gfir\.register"\()(%\w+), (%\w+), (%\w+)([^\n]*? : \()!ac\.bits<1>',
        r"\g<1>\g<4>, \g<3>, \g<4>\g<5>!ac.bits<8>",
        assembly,
    )
    assert count == 1
    _reject(tmp_path, package, assembly, "explicit register pin type")


def test_final_receipts_reject_retired_source_ir(
    tmp_path: Path, transaction_packages: dict[str, Path]
) -> None:
    final = transaction_packages["Clocked"].parent / "Clocked.ac"
    contents = final.read_text(encoding="utf-8")
    inputs = re.search(r"^\s*\^bb\d+\((%\w+): !ac\.bits<1>[^\n]*\):", contents, re.M)
    assert inputs, contents
    retired = (
        f'\n    %legacy_predicate = "ac.source.predicate"({inputs[1]})'
        " : (!ac.bits<1>) -> i1"
    )
    tampered = tmp_path / "retired-source-op.ac"
    tampered.write_text(
        contents[: inputs.end()] + retired + contents[inputs.end() :], encoding="utf-8"
    )
    native = _native() / "bin"
    commands = (
        [native / "pycircuit-opt", tampered, "--ac-verify-hardware"],
        [native / "pycircuit-emit", tampered, "--target", "cpp"],
        [native / "pycircuit-emit", tampered, "--target", "verilog"],
    )
    for command in commands:
        result = subprocess.run(
            command, capture_output=True, text=True, check=False, env=_environment()
        )
        assert result.returncode != 0
        assert "unregistered operation 'ac.source.predicate'" in result.stderr


def test_final_rule_does_not_admit_a_structured_state_write(
    tmp_path: Path, transaction_packages: dict[str, Path]
) -> None:
    final = transaction_packages["Top"].parent / "Top.ac"
    assembly = final.read_text(encoding="utf-8")
    rule = re.search(r'"ac\.rule"\([^\n]*\n\s*\^bb\d+\((?P<args>[^\n]*)\):\n', assembly)
    assert rule, assembly
    payload = re.search(r"(%\w+): !ac\.bits<8>", rule["args"])
    assert payload, rule["args"]
    tampered = tmp_path / "state-write-in-final.ac"
    tampered.write_text(
        assembly[: rule.end()]
        + f"    gfir.write @current, {payload[1]} : !ac.bits<8>\n"
        + assembly[rule.end() :],
        encoding="utf-8",
    )
    rejected = subprocess.run(
        [_native() / "bin" / "pycircuit-opt", tampered, "--ac-verify-hardware"],
        capture_output=True,
        text=True,
        check=False,
        env=_environment(),
    )
    assert rejected.returncode != 0
    assert "requires an ordered Rule or Method body" in rejected.stderr


def test_retired_transaction_registration_marker_rejects_saved_programs(
    tmp_path: Path, transaction_packages: dict[str, Path]
) -> None:
    package = transaction_packages["Top"]
    assembly = (package / "design.gfir.mlir").read_text(encoding="utf-8")
    entry = "module attributes {"
    assert assembly.startswith(entry)
    marker = entry + "ac.registration_entry, "
    _reject(
        tmp_path, package, assembly.replace(entry, marker, 1), "ac.registration_entry"
    )

    final = package.parent / "Top.ac"
    assembly = final.read_text(encoding="utf-8")
    assert assembly.startswith(entry)
    invalid = tmp_path / "forged-registration.ac"
    invalid.write_text(assembly.replace(entry, marker, 1), encoding="utf-8")
    rejected = subprocess.run(
        [_native() / "bin" / "pycircuit-opt", invalid, "--ac-verify-hardware"],
        capture_output=True,
        text=True,
        check=False,
        env=_environment(),
    )
    assert rejected.returncode != 0
    assert "ac.registration_entry" in rejected.stderr


@pytest.mark.parametrize("result", ["()", "(!ac.bits<1>)"], ids=["arity", "type"])
def test_branch_yields_match_the_structured_result_contract(
    tmp_path: Path, transaction_packages: dict[str, Path], result: str
) -> None:
    package = transaction_packages["Top"]
    assembly = (package / "design.gfir.mlir").read_text(encoding="utf-8")
    pattern = (
        r"(?P<branch>gfir\.if %\w+(?: \{[^}\n]*\})? : !ac\.bits<1> -> )"
        r"\(\)(?P<arm> \{\n"
        r"\s*gfir\.write @current, (?P<data>%\w+) : !ac\.bits<8>\n"
        r"\s*gfir\.yield)(?P<otherwise>\n\s*\} else \{\n\s*gfir\.yield)"
    )
    name = "%unused_branch_result = " if result != "()" else ""
    assembly, count = re.subn(
        pattern,
        name
        + r"\g<branch>"
        + result
        + r"\g<arm> \g<data> : !ac.bits<8>\g<otherwise> \g<data> : !ac.bits<8>",
        assembly,
    )
    assert count == 1
    _reject(tmp_path, package, assembly, "values must match the conditional results")


@pytest.mark.parametrize(
    "operation",
    [
        "ac.branch",
        "ac.state",
        "ac.state.read",
        "ac.state.write",
        "ac.formal.write",
        "ac.transaction",
        "ac.queue",
        "ac.queue.pop",
        "ac.queue.peek",
        "ac.queue.push",
        "ac.source.index",
        "ac.source.predicate",
    ],
)
def test_native_parser_no_longer_registers_retired_source_ops(
    tmp_path: Path,
    operation: str,
) -> None:
    old = tmp_path / "retired-source-op.ac"
    old.write_text(f'module {{ "{operation}"() : () -> () }}\n', encoding="utf-8")
    result = subprocess.run(
        [_native() / "bin" / "pycircuit-opt", old],
        capture_output=True,
        text=True,
        check=False,
        env=_environment(),
    )
    assert result.returncode != 0
    assert f"unregistered operation '{operation}'" in result.stderr


@pytest.mark.parametrize(
    "mutation, diagnostic",
    [
        ("computed", "initializer requires a closed constant value"),
        ("cyclic", "initializer requires a closed constant value"),
        ("wrong-reset-type", "reset value requires the same type as the initializer"),
    ],
)
def test_saved_state_initializer_and_reset_contracts(
    tmp_path: Path,
    transaction_packages: dict[str, Path],
    mutation: str,
    diagnostic: str,
) -> None:
    package = transaction_packages["Top"]
    assembly = (package / "design.gfir.mlir").read_text(encoding="utf-8")
    state = re.search(r"^(\s*)(gfir\.var @current init (%\w+))", assembly, re.M)
    port = re.search(
        r"gfir\.module @surface\.design\.Top\((%\w+): !ac\.bits<1>", assembly
    )
    assert state and port
    if mutation == "wrong-reset-type":
        replacement = f"{state[0]} reset({port[1]} : !ac.bits<1>)"
    else:
        rhs = state[3] if mutation == "computed" else "%computed_initializer"
        replacement = (
            f'{state[1]}%computed_initializer = "ac.bits.binary"({state[3]}, {rhs}) '
            '{opcode = "add"} : (!ac.bits<8>, !ac.bits<8>) -> !ac.bits<8>\n'
            f"{state[1]}gfir.var @current init %computed_initializer"
        )
    assembly = assembly[: state.start()] + replacement + assembly[state.end() :]
    _reject(tmp_path, package, assembly, diagnostic)


def test_saved_method_rejects_a_recursive_call_in_a_dead_arm(
    tmp_path: Path, transaction_packages: dict[str, Path]
) -> None:
    package = transaction_packages["Top"]
    assembly = (package / "design.gfir.mlir").read_text(encoding="utf-8")
    method = re.search(
        r"gfir\.method @step\((%\w+): !ac\.bits<8>\)[^\n]*\{\n", assembly
    )
    assert method, assembly
    dead_arm = (
        '      %never = "ac.bits.constant"() <{value = #ac.math_int<0>}> '
        ": () -> !ac.bits<1>\n"
        "      gfir.if %never : !ac.bits<1> -> () {\n"
        f'        %recursive = gfir.call self["step"]({method[1]}) '
        ": (!ac.bits<8>) -> !ac.bits<8>\n"
        "        gfir.yield\n"
        "      } else {\n"
        "        gfir.yield\n"
        "      }\n"
    )
    assembly = assembly[: method.end()] + dead_arm + assembly[method.end() :]
    _reject(tmp_path, package, assembly, "recursive GFIR methods are unsupported")


@pytest.mark.parametrize(
    "case, diagnostic",
    [
        ("foreign-state", "state must resolve to a local variable"),
        ("call-arity", "Method operands and results must match its signature"),
        ("call-input-type", "Method operands and results must match its signature"),
        ("method-result-type", "values must match the function results"),
        ("wide-guard", "guard requires one bit"),
    ],
)
def test_saved_owner_and_method_contracts(
    tmp_path: Path, transaction_packages: dict[str, Path], case: str, diagnostic: str
) -> None:
    package = transaction_packages["Top"]
    assembly = (package / "design.gfir.mlir").read_text(encoding="utf-8")
    call = (
        r'gfir\.call @child\["step"\]\((%\w+)\) : \(!ac\.bits<8>\)' r" -> !ac\.bits<8>"
    )
    if case == "foreign-state":
        assert "gfir.var @count " in assembly
        old, new = r"gfir\.write @current,", "gfir.write @count,"
    elif case == "call-arity":
        old, new = call, 'gfir.call @child["step"]() : () -> !ac.bits<8>'
    elif case == "call-input-type":
        old = r"(^\s*)(%\w+) = " + call
        new = (
            r'\1%bad_input = "ac.bits.constant"() <{value = #ac.math_int<1>}>'
            r" : () -> !ac.bits<1>\n"
            r'\1\2 = gfir.call @child["step"](%bad_input) : (!ac.bits<1>) -> !ac.bits<8>'
        )
    elif case == "wide-guard":
        old = r"(gfir\.method @step\((%\w+): !ac\.bits<8>\)[^\n]*\{\n)"
        new = r"\1      gfir.guard \2 : !ac.bits<8>\n"
    else:
        old = (
            r"(gfir\.method @step[^\n]*\{\n(?:      [^\n]*\n)*?)"
            r"      gfir\.yield %\w+ : !ac\.bits<8>"
        )
        new = (
            r'\1      %bad_result = "ac.bits.constant"() <{value = #ac.math_int<1>}>'
            r" : () -> !ac.bits<1>\n      gfir.yield %bad_result : !ac.bits<1>"
        )
    assembly, count = re.subn(old, new, assembly, flags=re.M)
    assert count == 1
    _reject(tmp_path, package, assembly, diagnostic)


@pytest.mark.parametrize(
    "case, diagnostic",
    [
        ("store", "state stores are forbidden in guards"),
        ("call", "calls are forbidden in guards"),
        ("assert", "effects are forbidden in guards"),
        ("nested-state", "requires direct ac.source.module placement"),
        ("non-bits-result", "a guard region must yield exactly one Bits predicate"),
    ],
)
def test_published_sac_keeps_effects_out_of_method_guards(
    tmp_path: Path, case: str, diagnostic: str
) -> None:
    source = tmp_path / "guard.py"
    source.write_text(
        """import pycircuit as ac

@ac.module
def Owner():
    state: ac.u8 = 0

    @ac.method
    def helper(delta: ac.u8) -> None:
        state = delta

    @ac.method(guard=lambda delta: delta != 0)
    def step(delta: ac.u8) -> None:
        state = delta
        helper(delta)
""",
        encoding="utf-8",
    )
    unit = tmp_path / "unit"
    _cli("compile", "-c", str(source), "--source-root", str(tmp_path), "-o", str(unit))
    body = unit / "guard.acir"
    optimizer = _native() / "bin" / "pycircuit-opt"

    def parse(path: Path):
        return subprocess.run(
            [optimizer, path],
            capture_output=True,
            text=True,
            check=False,
            env=_environment(),
        )

    accepted = parse(body)
    assert accepted.returncode == 0, accepted.stderr
    assembly = body.read_text(encoding="utf-8")
    method = re.search(
        r"  ac\.source\.method @step\((%\w+): !ac\.bits<8>\)\[(%\w+) = [^\n]* guard \{\n"
        r"(?P<body>.*?)"
        r"(?P<yield>\s*ac\.source\.yield (?P<predicate>%\w+) : !ac\.bits<1>)\n",
        assembly,
        re.S,
    )
    assert method
    argument, state, predicate = method[1], method[2], method["predicate"]
    if case == "non-bits-result":
        start, end = method.span("yield")
        invalid = f"      ac.source.yield {state} : !ac.state<!ac.bits<8>>"
        assembly = assembly[:start] + invalid + assembly[end:]
    else:
        statements = {
            "store": f"ac.source.store {state}, {argument} : (!ac.state<!ac.bits<8>>, !ac.bits<8>) -> ()",
            "call": f'ac.source.call self["helper"]({argument}) : (!ac.bits<8>) -> ()',
            "assert": f"ac.source.effect assert {predicate} : !ac.bits<1>",
            "nested-state": f"%nested = ac.source.state @nested init {argument} : !ac.bits<8>",
        }
        start = method.start("yield")
        assembly = assembly[:start] + f"      {statements[case]}\n" + assembly[start:]
    changed = tmp_path / "changed.acir"
    changed.write_text(assembly, encoding="utf-8")
    rejected = parse(changed)
    assert rejected.returncode != 0
    assert diagnostic in rejected.stderr


@pytest.mark.parametrize("collision", ["state", "instance"])
def test_saved_gfir_rejects_state_name_collisions(
    tmp_path: Path, transaction_packages: dict[str, Path], collision: str
) -> None:
    package = transaction_packages["Top"]
    assembly = (package / "design.gfir.mlir").read_text(encoding="utf-8")
    if collision == "state":
        pattern, replacement = r"^( +gfir\.var @current init [^\n]*)$", r"\1\n\1"
    else:
        pattern, replacement = (
            r"gfir\.instance @other of ",
            "gfir.instance @current of ",
        )
    assembly, count = re.subn(pattern, replacement, assembly, flags=re.M)
    assert count == 1
    _reject(tmp_path, package, assembly, "redefinition of symbol named 'current'")


def _published_design(tmp_path: Path, text: str) -> Path:
    source = tmp_path / "design.py"
    source.write_text(text, encoding="utf-8")
    unit = tmp_path / "unit"
    _cli(
        "compile",
        "-c",
        str(source),
        "--source-root",
        str(tmp_path),
        "--package-prefix",
        "contracts",
        "-o",
        str(unit),
    )
    package = tmp_path / "published"
    _cli(
        "link",
        "--top",
        "contracts.design.Top",
        "--target",
        "gfir",
        str(unit),
        "-o",
        str(package),
    )
    _cli(
        "link",
        "--from-gfir",
        str(package),
        "--target",
        "final",
        "-o",
        str(tmp_path / "accepted.ac"),
    )
    return package


def test_saved_state_rejects_a_different_nominal_type_with_the_same_width(
    tmp_path: Path,
) -> None:
    package = _published_design(
        tmp_path,
        """import pycircuit as ac

@ac.struct
class Word:
    data: ac.u8

@ac.struct
class Foreign:
    data: ac.u8

@ac.module
def Top(incoming: Word, other: Foreign) -> tuple[Word, Foreign]:
    current: Word = Word(data=0)

    @ac.rule
    def update() -> Foreign:
        if other.data != 0:
            current = incoming
        return other

    return current, update
""",
    )
    assembly = (package / "design.gfir.mlir").read_text(encoding="utf-8")
    foreign = ' !ac.struct<"contracts.design.Foreign">'
    state_type = ' !ac.struct<"contracts.design.Word">'
    bound = re.search(r"(%\w+) = %\w+ :" + re.escape(foreign), assembly)
    assert bound, assembly
    assembly, count = re.subn(
        r"gfir\.write @current, %\w+ :" + re.escape(state_type),
        f"gfir.write @current, {bound[1]} :{foreign}",
        assembly,
    )
    assert count == 1
    _reject(
        tmp_path,
        package,
        assembly,
        "state access payload type does not match its target",
    )


@pytest.mark.parametrize(
    "mutation, diagnostic",
    [
        ("unknown-field", "field"),
        ("missing-index", "row fields require one index"),
        ("wide-index", "complete unsigned range is not proven within bound extent"),
    ],
)
def test_saved_indexed_state_write_checks_its_projection(
    tmp_path: Path,
    mutation: str,
    diagnostic: str,
) -> None:
    package = _published_design(
        tmp_path,
        """import pycircuit as ac

@ac.struct
class Word:
    data: ac.u8

@ac.module
def Top(index: ac.u1, value: ac.u8) -> ac.u8:
    rows = ac.table[2, Word](init=Word(data=0))

    @ac.rule
    def update() -> None:
        rows[index].data = value

    return rows[index].data
""",
    )
    assembly = (package / "design.gfir.mlir").read_text(encoding="utf-8")
    write = re.search(
        r"gfir\.write @rows\[%\w+ : !ac\.bits<1>\], (%\w+) "
        r'\{row_fields = \["data"\]\} : !ac\.bits<8>',
        assembly,
    )
    assert write, assembly
    replacements = {
        "unknown-field": write[0].replace('"data"', '"absent"'),
        "missing-index": re.sub(r"\[%\w+ : !ac\.bits<1>\]", "", write[0]),
        "wide-index": re.sub(
            r"\[%\w+ : !ac\.bits<1>\]", f"[{write[1]} : !ac.bits<8>]", write[0]
        ),
    }
    _reject(
        tmp_path,
        package,
        assembly[: write.start()] + replacements[mutation] + assembly[write.end() :],
        diagnostic,
    )


@pytest.mark.parametrize(
    "statement, diagnostic",
    [
        (
            "%invalid = gfir.read @count : !ac.bits<8>",
            "requires a module graph or ordered body",
        ),
        (
            '%payload = "ac.bits.constant"() <{value = #ac.math_int<1>}> : () -> !ac.bits<8>\n'
            "      gfir.write @count, %payload : !ac.bits<8>",
            "requires an ordered Rule or Method body",
        ),
        (
            'gfir.effect log() {spec = {event = "trace", items = [], level = "info"}} : ()',
            "effect requires an ordered Rule or Method body",
        ),
    ],
    ids=["state-read", "state-write", "ordered-log"],
)
def test_saved_table_map_rejects_hidden_transaction_effects(
    tmp_path: Path,
    statement: str,
    diagnostic: str,
) -> None:
    package = _published_design(
        tmp_path,
        """import pycircuit as ac

@ac.module
def Top(values: ac.table[2, ac.u8], index: ac.u1) -> ac.u8:
    count: ac.u8 = 0

    @ac.rule
    def tick() -> None:
        count = count + 1

    return values.map(lambda element: element + 1)[index]
""",
    )
    assembly = (package / "design.gfir.mlir").read_text(encoding="utf-8")
    table = re.search(r'"ac\.table\.map"\([^\n]*\(\{\n +\^bb\d+\([^\n]*\):\n', assembly)
    assert table, assembly
    assembly = (
        assembly[: table.end()] + f"      {statement}\n" + assembly[table.end() :]
    )
    _reject(tmp_path, package, assembly, diagnostic)
