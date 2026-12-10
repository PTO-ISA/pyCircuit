"""End-to-end tests for the private per-source compile orchestration.

These use the real native source compiler: one source snapshot, explicitly
supplied managed interface units, and atomic publication of the four-file source
unit, then the existing link/emit path consumes the published artifacts and both
backends actually run.
"""

from __future__ import annotations

import os
import runpy
import shutil
from pathlib import Path

import pytest
from pycircuit._publication import _PublicationError
from pycircuit._source_compile import _compile_source_unit
from pycircuit._source_unit_files import _load_full_source_unit
from test_generic_assignment_roundtrip import (
    BENCH,
    COPY_CHILD,
    TOP,
    TYPES,
    _check_managed_trace,
    _link,
)

pytestmark = pytest.mark.system


def _tool(env_name: str, name: str) -> str:
    configured = os.environ.get(env_name)
    if configured:
        return configured
    found = shutil.which(name)
    if not found:
        raise AssertionError(f"set {env_name} or put {name} on PATH")
    return found


def _native() -> str:
    return _tool("PYCIRCUIT_SOURCE_COMPILER", "pycircuit-source-unit")


DECLARATION = TYPES

LEAF = """\
import pycircuit as ac
from demo.types import INITIAL

@ac.module
def Counter() -> ac.u8:
    state: ac.u8 = INITIAL

    @ac.rule
    def tick() -> None:
        state = (state + 1) & 255

    return state
"""

BROKEN = """\
import pycircuit as ac

@ac.module
def Broken():
    @ac.rule
    def tick() -> None:
        return 1
"""


def _workspace(tmp_path: Path) -> tuple[Path, Path]:
    root = tmp_path / "src"
    root.mkdir()
    units = tmp_path / "units"
    units.mkdir()
    return root, units


def _write(root: Path, name: str, text: str) -> Path:
    target = root / name
    target.write_text(text, encoding="utf-8")
    return target


def _compile(root: Path, units: Path, name: str, *, interface_units=(), replace=False):
    return _compile_source_unit(
        root / name,
        source_root=root,
        package="demo",
        native_compiler=_native(),
        output=units / Path(name).stem,
        interface_units=interface_units,
        replace=replace,
    )


def test_declaration_unit_closes_the_four_file_set(tmp_path: Path) -> None:
    root, units = _workspace(tmp_path)
    _write(root, "types.py", DECLARATION)

    result = _compile(root, units, "types.py")

    assert sorted(entry.name for entry in (units / "types").iterdir()) == [
        "types.d",
        "types.interface.acir",
        "types.acir",
        "unit.json",
    ]
    loaded = _load_full_source_unit(units / "types", owner=result.owner)
    assert 'ac.source.unit_kind = "implementation"' in loaded.body
    assert 'ac.source.unit_kind = "interface"' in loaded.interface
    for artifact in (loaded.body, loaded.interface):
        assert '"ac.constant"' in artifact
        assert 'sym_name = "demo.types.INITIAL"' in artifact
        assert "ac.source.module" not in artifact


def test_parent_compiles_from_a_header_only_provider_with_hidden_child(
    tmp_path: Path,
) -> None:
    root, units = _workspace(tmp_path)
    _write(root, "types.py", DECLARATION)
    _write(root, "counter.py", LEAF)
    published = _compile(root, units, "types.py")

    # Hide the provider's Python source, body, and depfile: only its managed
    # header remains, which is all a parent may consume.
    (root / "types.py").unlink()
    (units / "types" / published.body).unlink()
    (units / "types" / published.depfile).unlink()

    dependent = _compile(root, units, "counter.py", interface_units=[units / "types"])

    assert sorted(entry.name for entry in (units / "counter").iterdir()) == [
        "counter.d",
        "counter.interface.acir",
        "counter.acir",
        "unit.json",
    ]
    depfile = (units / "counter" / dependent.depfile).read_text(encoding="utf-8")
    assert str(units / "types" / published.interface) in depfile
    assert str(units / "types" / "unit.json") in depfile
    assert str(units / "types" / published.body) not in depfile


def test_depfile_targets_the_published_artifact_and_excludes_scratch(
    tmp_path: Path,
) -> None:
    root, units = _workspace(tmp_path)
    _write(root, "types.py", DECLARATION)
    _write(root, "counter.py", LEAF)
    _compile(root, units, "types.py")
    dependent = _compile(root, units, "counter.py", interface_units=[units / "types"])

    depfile = (units / "counter" / dependent.depfile).read_text(encoding="utf-8")
    target = str(units / "counter" / dependent.body)
    assert depfile.startswith(f"{target}: ")
    assert str(root / "counter.py") in depfile
    assert _native() in depfile
    for scratch_marker in (
        "pycircuit-source-compile-",
        ".transport.mlir",
        "header_0.acir",
        "consumed.json",
        ".acir.tmp",
    ):
        assert scratch_marker not in depfile, scratch_marker


def test_same_owner_replace_updates_all_four_files(tmp_path: Path) -> None:
    root, units = _workspace(tmp_path)
    _write(root, "types.py", DECLARATION)
    first = _compile(root, units, "types.py")
    before = {entry.name: entry.read_bytes() for entry in (units / "types").iterdir()}

    _write(root, "types.py", DECLARATION + "\nPUBLIC_LIMIT = 9\n")
    second = _compile(root, units, "types.py", replace=True)

    assert second.owner == first.owner
    after = {entry.name: entry.read_bytes() for entry in (units / "types").iterdir()}
    assert after.keys() == before.keys()
    for name in (second.body, second.interface):
        assert after[name] != before[name]
    for name in (second.depfile, "unit.json"):
        assert after[name] == before[name]
    loaded = _load_full_source_unit(units / "types", owner=second.owner)
    assert 'sym_name = "demo.types.PUBLIC_LIMIT"' in loaded.interface


def test_missing_and_broken_inputs_fail_closed(tmp_path: Path) -> None:
    root, units = _workspace(tmp_path)
    _write(root, "counter.py", LEAF)
    (units / "absent").mkdir()

    with pytest.raises(_PublicationError):
        _compile(root, units, "counter.py", interface_units=[units / "absent"])
    assert not (units / "counter").exists()

    _write(root, "broken.py", BROKEN)
    with pytest.raises(_PublicationError, match="None Rule cannot return a value"):
        _compile(root, units, "broken.py")
    assert not (units / "broken").exists()


def test_published_units_drive_the_existing_link_and_both_backends(
    tmp_path: Path,
) -> None:
    """The entry's real artifacts feed the existing link/emit path, and a small
    design runs on both backends with an independently stated expectation."""
    root, units = _workspace(tmp_path)
    expected = [254, 3, 3]
    _write(root, "types.py", DECLARATION)
    _write(root, "holder.py", COPY_CHILD)
    _write(
        root,
        "test_holder.py",
        BENCH.format(
            arguments=", other",
            reset_value=expected[0],
            committed_value=expected[1],
        ),
    )

    _compile(root, units, "types.py")
    _compile(root, units, "holder.py", interface_units=[units / "types"])
    _compile(
        root,
        units,
        "test_holder.py",
        interface_units=[units / "types", units / "holder"],
    )

    design = _link(
        [units / stem for stem in ("types", "holder", "test_holder")],
        tmp_path / "test_holder.ac",
        TOP,
    )
    before = design.read_bytes()
    _check_managed_trace(design, tmp_path / "run", expected)
    assert design.read_bytes() == before


_ORDERED_CASES = runpy.run_path(
    str(
        Path(__file__).parents[1]
        / "compiler/lit/Source/Inputs/local_binding_ordered_cases.py"
    )
)


@pytest.mark.parametrize("name,text", _ORDERED_CASES["negative_cases"]().items())
def test_ordered_rule_binding_rejections_preserve_published_unit(tmp_path, name, text):
    root, units = _workspace(tmp_path)
    _write(
        root,
        "ordered.py",
        'import pycircuit as ac\n@ac.module\ndef Top(a: ac.u8) -> {"result": ac.u8}:\n    return {"result": a}\n',
    )
    published = _compile(root, units, "ordered.py")
    output = units / "ordered"
    before = {
        path.relative_to(output).as_posix(): path.read_bytes()
        for path in output.rglob("*")
        if path.is_file()
    }
    _write(root, "invalid.py", text)
    with pytest.raises(_PublicationError, match="rejected the source"):
        _compile(root, units, "invalid.py")
    assert not (units / "invalid").exists(), name
    _write(root, "ordered.py", text)
    with pytest.raises(_PublicationError, match="rejected the source"):
        _compile(root, units, "ordered.py", replace=True)
    assert {
        path.relative_to(output).as_posix(): path.read_bytes()
        for path in output.rglob("*")
        if path.is_file()
    } == before
    _load_full_source_unit(output, owner=published.owner)
