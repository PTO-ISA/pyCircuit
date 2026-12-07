"""Live record declarations preserve their owning source through final HWIR."""

from __future__ import annotations

import re
import shutil
from pathlib import Path

import pytest
import test_public_emit as public
import test_source_preview_workflow as preview
import test_source_system_execution as execution

pytestmark = pytest.mark.system

_PROVIDER = """\
import pycircuit as ac

@ac.struct
class Pair:
    lo: ac.u4
    hi: bool
    third: ac.u4

@ac.struct
class Unused:
    ignored: bool
"""
_FACADE = "from checks.provider import Pair as ExportedPair\n"
_ROOT = """\
import pycircuit as ac
from checks.facade import ExportedPair

@ac.system
def Top():
    value: ExportedPair = ExportedPair(lo=3, hi=True, third=7)
    @ac.rule
    def tick():
        ac.log("info", "lo", value.lo)
        ac.log("info", "hi", value.hi)
        ac.log("info", "third", value.third)
"""


def _compile(
    source: Path,
    output: Path,
    providers: tuple[Path, ...] = (),
) -> None:
    command = [
        "compile",
        "-c",
        str(source),
        "--source-root",
        str(source.parent),
        "--package-prefix",
        "checks",
        "--ir",
        "sac",
        "-o",
        str(output),
    ]
    for unit in providers:
        command += ["-I", str(unit)]
    public._cli(*command)


def _publish_final(
    units: list[Path],
    output: Path,
    *,
    replace: bool = False,
    expected: int = 0,
):
    return public._cli(
        "link",
        *(str(unit) for unit in units),
        "--top",
        "checks.root.Top",
        "--ir",
        "structured",
        "--target",
        "final",
        "-o",
        str(output),
        *(["--replace"] if replace else []),
        expected=expected,
    )


@pytest.fixture(scope="module")
def design(tmp_path_factory: pytest.TempPathFactory) -> tuple[Path, list[Path]]:
    directory = tmp_path_factory.mktemp("structured-record-declarations")
    units = []
    for stem, text in (("provider", _PROVIDER), ("facade", _FACADE), ("root", _ROOT)):
        source = directory / f"{stem}.py"
        source.write_text(text, encoding="utf-8")
        unit = directory / stem
        _compile(source, unit, tuple(units))
        units.append(unit)
    final = directory / "final.ac"
    _publish_final(units, final)
    return final, units


def _record_line(text: str) -> str:
    lines = [
        line for line in text.splitlines() if 'ac.struct "checks.provider.Pair"' in line
    ]
    assert len(lines) == 1, lines
    return lines[0]


def test_live_record_declaration_is_owned_ordered_and_runs_in_both_backends(
    design: tuple[Path, list[Path]],
    tmp_path: Path,
) -> None:
    original, units = design
    final = tmp_path / "final.ac"
    shutil.copyfile(original, final)
    structure = _record_line(final.read_text(encoding="utf-8"))
    header = (units[0] / "provider.interface.sac").read_text(encoding="utf-8")
    for text in (structure, _record_line(header)):
        assert re.findall(r'name = "(\w+)"', text) == ["lo", "hi", "third"]
        assert 'path = "provider.py"' in text
    assert "checks.facade.ExportedPair" not in final.read_text(encoding="utf-8")
    assert "checks.provider.Unused" not in re.findall(
        r'ac.struct "([^"]+)"', final.read_text(encoding="utf-8")
    )

    for target in ("cpp", "verilog"):
        binary = execution._bundle(final, tmp_path, target)
        args = ["--cycles", "2"] if target == "cpp" else ["+cycles=2"]
        output = execution._ok(execution._run([str(binary), *args], timeout=20))
        rows = execution._records(output)
        for name, expected in (("lo", 3), ("hi", 1), ("third", 7)):
            assert [row[2] for row in execution._observations(rows, "log", name)] == [
                expected
            ] * 4


def test_changed_provider_interface_preserves_published_final(
    tmp_path: Path,
) -> None:
    units = []
    for stem, text in (("provider", _PROVIDER), ("facade", _FACADE), ("root", _ROOT)):
        source = tmp_path / f"{stem}.py"
        source.write_text(text, encoding="utf-8")
        unit = tmp_path / stem
        _compile(source, unit, tuple(units))
        units.append(unit)
    final, fresh = tmp_path / "final.ac", tmp_path / "fresh.ac"
    _publish_final(units, final)
    prior = final.read_bytes()
    header = units[0] / "provider.interface.sac"
    contents = header.read_text(encoding="utf-8")
    assert 'name = "third"' in contents
    header.write_text(
        contents.replace('name = "third"', 'name = "forged"'), encoding="utf-8"
    )
    for output, replace in ((final, True), (fresh, False)):
        rejected = _publish_final(units, output, replace=replace, expected=1)
        assert (
            "interface is stale or differs from the body-derived interface"
            in rejected.stderr
        )
    assert not fresh.exists()
    assert final.read_bytes() == prior


@pytest.mark.parametrize(
    ("case", "before", "after", "diagnostic"),
    [
        ("duplicate-field", 'name = "hi"', 'name = "lo"', r"duplicate|field"),
        (
            "foreign-owner",
            'path = "provider.py"',
            'path = "foreign.py"',
            r"owner|source",
        ),
        (
            "retired-constructor",
            '{ac.declaration_role = "definition"',
            '{constructor = @checks.provider.Pair.__init__, ac.declaration_role = "definition"',
            r"retired struct constructor binding",
        ),
    ],
)
def test_final_record_shape_and_authority_fail_closed(
    design: tuple[Path, list[Path]],
    tmp_path: Path,
    case: str,
    before: str,
    after: str,
    diagnostic: str,
) -> None:
    final, _ = design
    original = final.read_text(encoding="utf-8")
    line = _record_line(original)
    assert before in line
    forged = tmp_path / f"{case}.ac"
    forged.write_text(
        original.replace(line, line.replace(before, after, 1)), encoding="utf-8"
    )
    verified = execution._run(
        [
            str(public._native() / "bin/pycircuit-link"),
            "--design",
            str(forged),
            "--verify-only",
            "--require-final",
        ],
    )
    assert verified.returncode == 1
    assert re.search(diagnostic, verified.stderr, re.IGNORECASE)
    for target in ("cpp", "verilog"):
        output = tmp_path / target
        public._emit(final, target, output)
        snapshot = preview._tree_bytes(output)
        rejected = public._emit(forged, target, output, replace=True, expected=1)
        assert re.search(diagnostic, rejected.stderr, re.IGNORECASE)
        assert preview._tree_bytes(output) == snapshot
