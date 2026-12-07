"""Authenticated SAC interfaces retain public closure and cycle diagnostics."""

from __future__ import annotations

import json
from pathlib import Path

import pytest
from test_driver_compile_link import _tree
from test_source_system_execution import _cli, _compile, _install, _ok, _run

pytestmark = pytest.mark.system

CHILD = """from typing import Annotated
import pycircuit as ac

@ac.module
def Child(x: Annotated[int, range(1 << 8)], *, N: int = 3) -> {
    "y": Annotated[int, range(1 << 8)]
}:
    return {"y": x}
"""

PARENT = """from typing import Annotated
import pycircuit as ac
from checks.child import Child

@ac.module
def Parent(
    x: Annotated[int, range(1 << 8)], unused: Annotated[int, range(1 << 8)]
) -> {"y": Annotated[int, range(1 << 8)]}:
    child = Child(N=5)
    child(x=x)
    return {"y": child.y}
"""

TOP = "checks.parent.Parent"


def _payload(unit: Path, kind: str) -> Path:
    receipt = json.loads((unit / "unit.json").read_text())
    return unit / receipt["files"][kind]


def _verify_pair(body: Path, header: Path, owners: Path):
    return _run(
        [
            str(_install() / "bin/pycircuit-link"),
            "--verify-only",
            "--body",
            str(body),
            "--header",
            str(header),
            "--unit-owner-out",
            str(owners),
        ]
    )


@pytest.fixture
def parent_units(tmp_path):
    source = tmp_path / "source"
    source.mkdir()
    child_path, parent_path = source / "child.py", source / "parent.py"
    child, parent = tmp_path / "child", tmp_path / "parent"
    child_path.write_text(CHILD)
    parent_path.write_text(PARENT)
    _ok(_compile(source, child_path.name, child, ir="sac"))
    body = _payload(child, "body")
    original = body.read_bytes()
    child_path.unlink()
    body.unlink()
    try:
        _ok(_compile(source, parent_path.name, parent, [child], ir="sac"))
    finally:
        body.write_bytes(original)
    return parent_path, child, parent


@pytest.mark.parametrize(
    "before,after,diagnostic",
    [
        ('sac.stage = "source"', 'sac.stage = "final"', "sac.stage=source"),
        (
            'sac.unit_kind = "implementation"',
            'sac.unit_kind = "interface"',
            "sac.unit_kind=implementation",
        ),
        ("sac.exports =", "sac.other_exports =", "body-derived interface"),
    ],
)
def test_native_interface_witness_preserves_prior_output_on_malformed_body(
    tmp_path, parent_units, before, after, diagnostic
):
    _, child, parent = parent_units
    for unit, symbol in [(child, "checks.child.Child"), (parent, TOP)]:
        header = _payload(unit, "interface")
        public = header.read_text()
        assert f"sac.module.import @{symbol}" in public
        assert not any(
            line.startswith("  sac.module @") for line in public.splitlines()
        )
        assert 'sac.unit_kind = "interface"' in public
        _ok(
            _verify_pair(_payload(unit, "body"), header, tmp_path / f"{unit.name}.json")
        )

    body, header = _payload(parent, "body"), _payload(parent, "interface")
    text = body.read_text()
    assert "#ac.math_int<5>" in text
    assert text.count("sac.instance ") == 1
    assert text.count("sac.call ") == 1
    assert text.count(before) == 1
    malformed = tmp_path / "malformed.sac"
    malformed.write_text(text.replace(before, after, 1))
    owners = tmp_path / "parent.json"
    original = owners.read_bytes()
    fresh = tmp_path / "rejected.json"
    for output in (fresh, owners):
        rejected = _verify_pair(malformed, header, output)
        assert rejected.returncode == 1 and diagnostic in rejected.stderr, rejected
    assert not fresh.exists()
    assert owners.read_bytes() == original


def test_combinational_feedback_cannot_publish_or_replace_final(tmp_path, parent_units):
    path, child, parent = parent_units
    final = tmp_path / "parent.ac"
    _ok(
        _cli(
            "link",
            "--ir",
            "structured",
            str(child),
            str(parent),
            "--top",
            TOP,
            "--target",
            "final",
            "-o",
            str(final),
        )
    )
    before = final.read_bytes()
    emitted = {}
    for target in ("cpp", "verilog"):
        output = tmp_path / target
        _ok(_cli("emit", str(final), "--target", target, "-o", str(output)))
        ports = json.loads((output / "ports.json").read_text())
        assert [(row["name"], row["width"]) for row in ports["inputs"]] == [
            ("x", 8),
            ("unused", 8),
        ]
        assert [(row["name"], row["width"]) for row in ports["outputs"]] == [("y", 8)]
        emitted[output] = _tree(output)

    # SAC represents the complete binding. The closed graph distinguishes a
    # combinational cycle from feedback through clocked storage.
    path.write_text(PARENT.replace("child(x=x)", "child(x=child.y)"))
    cyclic = tmp_path / "cyclic"
    _ok(_compile(path.parent, path.name, cyclic, [child], ir="sac"))
    saved = tmp_path / "cyclic GFIR"
    _ok(
        _cli(
            "link",
            "--ir",
            "structured",
            str(child),
            str(cyclic),
            "--top",
            TOP,
            "--target",
            "gfir",
            "-o",
            str(saved),
        )
    )
    absent = tmp_path / "absent.ac"
    for output, replace in ((absent, ()), (final, ("--replace",))):
        rejected = _cli(
            "link",
            "--from-gfir",
            str(saved),
            "--target",
            "final",
            "-o",
            str(output),
            *replace,
        )
        assert rejected.returncode == 1, rejected.stdout
        assert (
            "structured GFIR combinational cycle in field dependencies"
            in rejected.stderr
        )
    assert not absent.exists()
    assert final.read_bytes() == before
    for output, expected in emitted.items():
        assert _tree(output) == expected


@pytest.mark.parametrize(
    "binding,diagnostic",
    (
        ("child()", "Module binding arguments"),
        ("child(x=x)\n    child(x=unused)", "requires one complete binding"),
        ("child(unknown=x)", "unknown callable keyword argument"),
    ),
)
def test_structural_pins_require_one_complete_binding(
    tmp_path, parent_units, binding, diagnostic
):
    path, child, parent = parent_units
    before = _tree(parent)
    path.write_text(PARENT.replace("child(x=x)", binding))
    fresh = tmp_path / "unpublished"
    result = _compile(path.parent, path.name, fresh, [child], ir="sac")
    assert result.returncode == 1 and diagnostic in result.stderr, result.stderr
    assert not fresh.exists()
    result = _cli(
        "compile",
        "-c",
        str(path),
        "--source-root",
        str(path.parent),
        "--package-prefix",
        "checks",
        "-I",
        str(child),
        "-o",
        str(parent),
        "--replace",
    )
    assert result.returncode == 1 and diagnostic in result.stderr, result.stderr
    assert _tree(parent) == before


LOGICAL_CHILD = """from typing import Annotated
import pycircuit as ac

@ac.module
def Child(flag: bool, count: Annotated[int, range(256)]) -> {"y": ac.u8}:
    return {"y": count}
"""

LOGICAL_PARENT = """from typing import Annotated
import pycircuit as ac
from checks.child import Child

@ac.module
def Parent(
    flag: bool, count: Annotated[int, range(256)], bit: ac.u1, word: ac.u8
) -> {{"y": ac.u8}}:
{body}
"""


@pytest.mark.parametrize(
    "call",
    [
        '    result = Child({flag}, {count})\n    return {{"y": result}}\n',
        '    child = Child()\n    child({flag}, {count})\n    return {{"y": child.y}}\n',
    ],
    ids=["direct", "separate-pins"],
)
def test_imported_module_arguments_keep_their_declared_source_kinds(tmp_path, call):
    source = tmp_path / "source"
    source.mkdir()
    child_source = source / "child.py"
    child_source.write_text(LOGICAL_CHILD)
    child = tmp_path / "child"
    _ok(_compile(source, child_source.name, child, ir="sac"))
    header = _payload(child, "interface")
    contract = 'argument_kinds = {count = "integer", flag = "boolean"}'
    assert contract in header.read_text()
    child_source.unlink()

    parent_source = source / "parent.py"
    parent = tmp_path / "parent"
    parent_source.write_text(
        LOGICAL_PARENT.format(body=call.format(flag="flag", count="count"))
    )
    _ok(_compile(source, parent_source.name, parent, [child], ir="sac"))
    linked = tmp_path / "graph"
    _ok(
        _cli(
            "link",
            str(child),
            str(parent),
            "--top",
            TOP,
            "--target",
            "gfir",
            "-o",
            str(linked),
        )
    )
    assert "argument_kinds" not in (linked / "design.gfir.mlir").read_text()

    for flag, count, kind in (("bit", "count", "Boolean"), ("flag", "word", "Integer")):
        parent_source.write_text(
            LOGICAL_PARENT.format(body=call.format(flag=flag, count=count))
        )
        absent = tmp_path / ("invalid-" + kind)
        result = _compile(source, parent_source.name, absent, [child], ir="sac")
        assert result.returncode == 1
        assert f"binding boundary requires declared {kind} source kind" in result.stderr
        assert not absent.exists()

    edited = tmp_path / "false-interface.sac"
    edited.write_text(
        header.read_text().replace(contract, contract.replace("integer", "fixed_bits"))
    )
    owners = tmp_path / "changed-owners.json"
    result = _verify_pair(_payload(child, "body"), edited, owners)
    assert result.returncode == 1 and "body-derived interface" in result.stderr
    assert not owners.exists()
