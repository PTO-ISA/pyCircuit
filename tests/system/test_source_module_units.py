"""Nominal Packet state and imported Module contracts through Source ACIR interfaces."""

from __future__ import annotations

import re
from pathlib import Path
from types import SimpleNamespace

import pytest
import test_public_emit as public
import test_source_system_execution as execution
from test_control_flow_source_fixtures import _dual_trace
from test_source_literal_constants import _link_raw
from test_source_unit_packet import PACKET, UnitResult, _compile_unit

pytestmark = pytest.mark.system

_PROBE = """\
import pycircuit as ac
from demo.packet import Request

@ac.module
def AccumulatorProbe(request: Request, *, initial: int = 2) -> ac.u8:
    total: ac.u8 = initial
    @ac.rule
    def forward(owned=total):
        if request.valid:
            owned = request.value
    return total
"""
_ROOT = """\
import pycircuit as ac
from demo.packet import Request
from demo.probe import AccumulatorProbe

@ac.system
def Top():
    request: Request = Request(value=3, valid=True)
    phase: ac.u3 = 0
    small = AccumulatorProbe(request)
    large = AccumulatorProbe(request, initial=4)
    @ac.rule
    def monitor():
        ac.log("info", "result", small, large)
        if phase == 0:
            request = Request(value=9, valid=False)
        phase = (phase + 1) & 7
"""


def _compile(
    directory: Path,
    filename: str,
    text: str,
    headers: tuple[Path, ...] = (),
) -> UnitResult:
    source = directory / "source"
    source.mkdir(exist_ok=True)
    file = source / filename
    file.write_text(text, encoding="utf-8")
    return _compile_unit(
        file, source_root=source, output_root=directory, headers=headers
    )


def _link_probe(units: list[UnitResult], output: Path):
    pairs = [SimpleNamespace(body=unit.body, header=unit.interface) for unit in units]
    return _link_raw(pairs, output, top="demo.root.Top")


@pytest.fixture
def packet_and_probe(tmp_path: Path) -> tuple[UnitResult, UnitResult]:
    packet = _compile(tmp_path, "packet.py", PACKET)
    execution._ok(packet.completed)
    probe = _compile(tmp_path, "probe.py", _PROBE, (packet.interface,))
    execution._ok(probe.completed)
    return packet, probe


def _probe_line(path: Path) -> str:
    lines = [
        line
        for line in path.read_text(encoding="utf-8").splitlines()
        if "ac.source.module.import @demo.probe.AccumulatorProbe(" in line
    ]
    assert len(lines) == 1, lines
    return lines[0]


def test_probe_exports_nominal_fixed_result_and_a_real_default_integer(
    packet_and_probe: tuple[UnitResult, UnitResult],
) -> None:
    packet, probe = packet_and_probe
    assert 'ac.struct "demo.packet.Request"' in packet.interface.read_text(
        encoding="utf-8"
    )
    interface = _probe_line(probe.interface)
    body = probe.body.read_text(encoding="utf-8")
    assert "!ac.struct<" in interface and "demo.packet.Request" in interface
    assert (
        'input_names = ["request"]' in interface
        and 'output_names = ["result"]' in interface
    )
    assert 'result_kinds = {result = "fixed_bits"}' in interface
    assert 'path = "probe.py"' in interface
    assert 'name = "initial"' in interface and "#ac.math_int<2>" in interface
    assert "ac.source.state @total " in body and "ac.source.state @owned " not in body
    assert "ac.source.module.import @demo.probe.AccumulatorProbe(" not in body

    checked = execution._run(
        [
            str(public._native() / "bin/pycircuit-link"),
            "--verify-only",
            "--body",
            str(probe.body),
            "--header",
            str(probe.interface),
        ]
    )
    execution._ok(checked)


def test_header_only_consumer_keeps_both_specializations_and_invalid_request_holds(
    tmp_path: Path,
    packet_and_probe: tuple[UnitResult, UnitResult],
) -> None:
    packet, probe = packet_and_probe
    bodies = {unit.body: unit.body.read_bytes() for unit in (packet, probe)}
    for filename in ("packet.py", "probe.py"):
        (tmp_path / "source" / filename).unlink()
    for body in bodies:
        body.unlink()
    root = _compile(tmp_path, "root.py", _ROOT, (packet.interface, probe.interface))
    execution._ok(root.completed)
    root_ir = root.body.read_text(encoding="utf-8")
    instances = [line for line in root_ir.splitlines() if "ac.source.instance" in line]
    assert len(instances) == 2 and all(
        "@demo.probe.AccumulatorProbe" in line for line in instances
    )
    for name, actual in (("small", 2), ("large", 4)):
        line = next(line for line in instances if f"@{name} of" in line)
        assert "integer_actuals" in line and f"#ac.math_int<{actual}>" in line
    assert "ac.struct.create" in root_ir and "ac.source.state @request " in root_ir

    for body, contents in bodies.items():
        body.write_bytes(contents)
    final = tmp_path / "root.ac"
    execution._ok(_link_probe([packet, probe, root], final))
    for unit in (packet, probe, root):
        for artifact in (unit.body, unit.interface, unit.transport):
            artifact.unlink()
    assert 'instance_name = "small"' in final.read_text()
    assert 'instance_name = "large"' in final.read_text()
    traces = _dual_trace(final, tmp_path, 3)
    assert [
        tuple(int(value["value"]) for value in row["values"])
        for row in traces
        if row["kind"] == "log" and row["spec"]["event"] == "result"
    ] == [(2, 4)] * 2 + [(3, 3)] * 4


@pytest.mark.parametrize(
    ("needle", "replacement", "diagnostic"),
    [
        (
            ', result_kinds = {result = "fixed_bits"}',
            "",
            "Source ACIR interface is stale",
        ),
        (
            'result_kinds = {result = "fixed_bits"}',
            'result_kinds = {result = "boolean"}',
            "boolean source results require Bits1",
        ),
        ('path = "probe.py"', 'path = "packet.py"', "Source ACIR interface is stale"),
        (
            "methods = []",
            'methods = [], root_kind = "system"',
            "a System declaration takes no inputs, outputs or parameters",
        ),
    ],
    ids=[
        "missing-result-contract",
        "forged-boolean-result",
        "declaring-owner",
        "root-only-role",
    ],
)
def test_valid_native_pair_cannot_authenticate_a_forged_probe_header(
    tmp_path: Path,
    packet_and_probe: tuple[UnitResult, UnitResult],
    needle: str,
    replacement: str,
    diagnostic: str,
) -> None:
    packet, probe = packet_and_probe
    root = _compile(tmp_path, "root.py", _ROOT, (packet.interface, probe.interface))
    execution._ok(root.completed)
    final = tmp_path / "root.ac"
    execution._ok(_link_probe([packet, probe, root], final))
    preserved = final.read_bytes()
    header = probe.interface.read_text(encoding="utf-8")
    declaration = _probe_line(probe.interface)
    assert needle in declaration
    probe.interface.write_text(
        header.replace(declaration, declaration.replace(needle, replacement, 1))
    )
    for output in (tmp_path / "fresh.ac", final):
        rejected = _link_probe([packet, probe, root], output)
        assert rejected.returncode != 0
        assert diagnostic in rejected.stderr
    assert final.read_bytes() == preserved
    assert not (tmp_path / "fresh.ac").exists()


@pytest.mark.parametrize(
    ("expression", "reason"),
    [
        ("False", r"aggregate literal requires contextual zero"),
        ("Missing(value=3, valid=True)", r"unsupported hardware expression"),
        ("Request(3, value=4)", r"named|field|initializer"),
        ("Request(unknown=3)", r"unknown|field|initializer"),
        ("Request(value=256, valid=True)", r"interval|range|width|initializer"),
        ("Other(value=3, valid=True)", r"nominal|initializer|type"),
    ],
    ids=[
        "boolean",
        "unknown-constructor",
        "mixed-field-binding",
        "unknown-field",
        "overflow",
        "wrong-nominal",
    ],
)
def test_invalid_state_initializer_never_produces_a_source_unit(
    tmp_path: Path,
    packet_and_probe: tuple[UnitResult, UnitResult],
    expression: str,
    reason: str,
) -> None:
    packet, probe = packet_and_probe
    extra = _compile(
        tmp_path,
        "other.py",
        "import pycircuit as ac\n@ac.struct\nclass Other:\n    value: ac.u8\n    valid: bool\n",
    )
    execution._ok(extra.completed)
    source = _ROOT.replace(
        "from demo.packet import Request",
        "from demo.packet import Request\nfrom demo.other import Other",
    )
    source = source.replace("Request(value=3, valid=True)", expression)
    rejected = _compile(
        tmp_path,
        "invalid_reset.py",
        source,
        (packet.interface, probe.interface, extra.interface),
    )
    assert rejected.completed.returncode != 0
    assert re.search(reason, rejected.completed.stderr, re.I)
    assert not rejected.body.exists() and not rejected.interface.exists()


@pytest.mark.parametrize(
    ("return_type", "result", "producer"),
    [
        ("{}", "value", ""),
        ("tuple[{}]", "(value,)", ""),
        (
            "{}",
            "leaf(value)",
            "@ac.module\ndef leaf(value: {0}) -> {0}:\n    return value\n",
        ),
    ],
    ids=["scalar", "singleton-tuple", "child-result"],
)
def test_typed_module_return_cannot_reclassify_boolean_as_integer(
    tmp_path: Path,
    return_type: str,
    result: str,
    producer: str,
) -> None:
    source = tmp_path / "result.py"
    integer = "Annotated[int, range(1 << 1)]"

    def design(actual: str) -> str:
        return f"""import pycircuit as ac
from typing import Annotated

{producer.format(actual)}
@ac.module
def Top(value: {actual}) -> {return_type.format(integer)}:
    return {result}
"""

    unit = tmp_path / "unit"
    args = (
        "compile",
        "-c",
        str(source),
        "--source-root",
        str(tmp_path),
        "--package-prefix",
        "checks",
    )
    source.write_text(design(integer), encoding="utf-8")
    public._cli(*args, "-o", str(unit))
    header = (unit / "result.interface.acir").read_text(encoding="utf-8")
    assert re.search(r'result_kinds = \{[^{}]+ = "integer"\}', header)
    before = public._tree(unit)

    source.write_text(design("bool"), encoding="utf-8")
    fresh = tmp_path / "fresh"
    for output, flags in ((fresh, ()), (unit, ("--replace",))):
        reject = public._cli(*args, "-o", str(output), *flags, expected=1)
        assert (
            "source Boolean and Integer kinds cannot be implicitly converted"
            in reject.stderr
        )
    assert not fresh.exists()
    assert public._tree(unit) == before


@pytest.mark.parametrize(
    ("call", "reason"),
    [
        ("AccumulatorProbe()", r"request|arity|required|actual|operand"),
        (
            "AccumulatorProbe(request, initial=request.value)",
            r"static|integer|constant",
        ),
        ("AccumulatorProbe(request, 4, initial=4)", r"duplicate|argument|parameter"),
    ],
    ids=["missing-request", "runtime-static-parameter", "duplicate-static-parameter"],
)
def test_malformed_instance_actuals_are_rejected(
    tmp_path: Path,
    packet_and_probe: tuple[UnitResult, UnitResult],
    call: str,
    reason: str,
) -> None:
    packet, probe = packet_and_probe
    result = _compile(
        tmp_path,
        "invalid_actual.py",
        _ROOT.replace("AccumulatorProbe(request)", call),
        (packet.interface, probe.interface),
    )
    assert result.completed.returncode != 0
    assert re.search(reason, result.completed.stderr, re.I)
    assert not result.body.exists() and not result.interface.exists()


@pytest.mark.parametrize(
    ("statement", "reason"),
    [
        ("return", r"unsupported hardware expression"),
        (
            "print(request.value)\n        return request.value",
            r"print|call|expression",
        ),
        ("return self.missing", r"self|field|binding"),
        ("return missing", r"missing|binding"),
        ("return False", r"return|type|boundary"),
    ],
    ids=[
        "bare-return",
        "host-call",
        "self-member",
        "unbound-name",
        "wrong-result-type",
    ],
)
def test_unreferenced_named_rule_still_has_a_checked_body(
    tmp_path: Path,
    packet_and_probe: tuple[UnitResult, UnitResult],
    statement: str,
    reason: str,
) -> None:
    packet, _ = packet_and_probe
    source = _PROBE.replace(
        "    return total",
        "    @ac.rule\n    def unused() -> ac.u8:\n        "
        + statement
        + "\n    return total",
    )
    unit = _compile(tmp_path, "malformed_rule.py", source, (packet.interface,))
    assert unit.completed.returncode != 0
    assert re.search(reason, unit.completed.stderr, re.I)
    assert not unit.body.exists() and not unit.interface.exists()
