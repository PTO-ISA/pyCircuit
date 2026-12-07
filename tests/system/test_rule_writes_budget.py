"""Keep source Rule writer budgets and the later owner-enable proof distinct."""

from __future__ import annotations

import os
import subprocess
from pathlib import Path

import pytest
from pycircuit._source_capture import _capture_source_file
from pycircuit._source_transport import _emit_source_transport
from test_public_emit import _environment, _native
from test_source_system_execution import _cli, _ok

pytestmark = pytest.mark.system

HEADER = """import pycircuit as ac

@ac.struct
class Out:
    value: ac.u8

"""


def _writer_rules(count: int, *, conditional: bool) -> str:
    if conditional:
        body = "(value, data, enable):\n    if enable:\n        value = data\n"
    else:
        body = "(value, data):\n    value = data\n"
    return "".join(f"@ac.rule\ndef put{i}{body}" for i in range(count))


def _analyze(path: Path, source: str) -> subprocess.CompletedProcess[str]:
    path.write_text(source, encoding="utf-8")
    capture = _emit_source_transport(
        _capture_source_file(path, source_root=path.parent)
    )
    return subprocess.run(
        [
            _native() / "bin" / "pycircuit-opt",
            "--ac-analyze-rule-writes",
            "-o",
            os.devnull,
        ],
        input=capture,
        env=_environment(),
        text=True,
        capture_output=True,
        check=False,
        timeout=120,
    )


@pytest.mark.parametrize("overflow", (False, True), ids=("exact-cap", "one-past"))
def test_pending_writer_pair_cap(tmp_path: Path, overflow: bool) -> None:
    lines = [
        HEADER,
        _writer_rules(160, conditional=True),
        "@ac.module\ndef Top(p: ac.u1, data: ac.u8) -> Out:\n",
    ]
    lines.extend(f"    v{i}: ac.u8 = 0\n" for i in range(12))
    # C(128, 2) + C(11, 2) + 9 * C(2, 2) = 8192 independent obligations.
    writer = 0
    for owner, writes in enumerate([128, 11] + [2] * (10 if overflow else 9)):
        for _ in range(writes):
            lines.append(f"    put{writer}(v{owner}, data, p)\n")
            writer += 1
    lines.append("    return Out(value=v0)\n")
    result = _analyze(tmp_path / "pairs.py", "".join(lines))
    assert result.returncode == int(overflow), result.stderr
    if overflow:
        assert "pending pair budget exhausted" in result.stderr
    else:
        assert "collected 8192 overlapping writer pairs" in result.stderr


@pytest.mark.parametrize("modules", (1, 4), ids=("fits", "shared-cap"))
def test_source_writer_work_cap_includes_unused_modules(
    tmp_path: Path, modules: int
) -> None:
    lines = [HEADER, _writer_rules(1000, conditional=False)]
    for ordinal in range(modules):
        lines.append(f"@ac.module\ndef Top{ordinal}(data: ac.u8) -> Out:\n")
        lines.extend(f"    v{i}: ac.u8 = 0\n" for i in range(1000))
        lines.extend(f"    put{i}(v{i}, data)\n" for i in range(1000))
        lines.append("    return Out(value=v999)\n")
    result = _analyze(tmp_path / "work.py", "".join(lines))
    assert result.returncode == int(modules != 1), result.stderr
    if modules == 1:
        assert "overlapping writer pairs" not in result.stderr
    else:
        assert "work budget exhausted" in result.stderr


def _files(directory: Path) -> dict[Path, bytes]:
    return {
        path.relative_to(directory): path.read_bytes()
        for path in directory.rglob("*")
        if path.is_file()
    }


def _write_final(
    tmp_path: Path, body: str
) -> tuple[subprocess.CompletedProcess[str], Path]:
    source = tmp_path / "writers.py"
    source.write_text(
        HEADER + _writer_rules(2, conditional=True) + body, encoding="utf-8"
    )
    original = source.read_bytes()
    unit = tmp_path / "unit"
    captured = _cli(
        "compile",
        "-c",
        str(source),
        "--source-root",
        str(tmp_path),
        "--package-prefix",
        "checks",
        "-o",
        str(unit),
    )
    _ok(captured)
    assert "collected 1 overlapping writer pairs" in captured.stderr
    files = _files(unit)
    graph = tmp_path / "saved"
    _ok(
        _cli(
            "link",
            str(unit),
            "--target",
            "gfir",
            "--top",
            "checks.writers.Top",
            "-o",
            str(graph),
        )
    )
    saved = _files(graph)
    final = tmp_path / "final.ac"
    refined = _cli(
        "link", "--from-gfir", str(graph), "--target", "final", "-o", str(final)
    )
    assert source.read_bytes() == original
    assert _files(unit) == files
    assert _files(graph) == saved
    return refined, final


@pytest.mark.parametrize("second", ("~p", "q"), ids=("complementary", "independent"))
def test_writer_plan_is_not_an_owner_enable_proof(tmp_path: Path, second: str) -> None:
    result, final = _write_final(
        tmp_path,
        f"""@ac.module
def Top(p: ac.u1, q: ac.u1, data: ac.u8) -> Out:
    value: ac.u8 = 7
    put0(value, data, p)
    put1(value, data, {second})
    return Out(value=value)
""",
    )
    if second == "~p":
        _ok(result)
        assert final.is_file()
    else:
        assert result.returncode == 1
        assert (
            "unordered writers have a possible field/address collision" in result.stderr
        )
        for name in ("put0", "put1"):
            line = next(
                index
                for index, text in enumerate(
                    (tmp_path / "writers.py").read_text(encoding="utf-8").splitlines(),
                    start=1,
                )
                if text.startswith(f"    {name}(")
            )
            assert (
                f'writers.py:{line}:5: note: conflicting Rule "{name}"' in result.stderr
            )
        assert not final.exists()


def test_complementary_grants_require_an_acyclic_producer(tmp_path: Path) -> None:
    result, final = _write_final(
        tmp_path,
        """@ac.struct
class Flag:
    value: ac.u1

@ac.module
def Flip(p: ac.u1) -> Flag:
    return Flag(value=~p)

@ac.module
def Top(data: ac.u8) -> Out:
    value: ac.u8 = 7
    a = Flip(b.value)
    b = Flip(a.value)
    grant = a.value
    put0(value, data, grant)
    put1(value, data, ~grant)
    return Out(value=value)
""",
    )
    assert result.returncode == 1
    assert "structured GFIR combinational cycle in field dependencies" in result.stderr
    assert not final.exists()


@pytest.mark.parametrize(
    "width, owners, modules, physical",
    ((8, 2, 1, True), (1_000_000, 32, 1, False), (1_000_000, 20, 2, True)),
    ids=("small", "physical-budget", "selected-owner-only"),
)
def test_wide_write_grants_stay_compact_until_physical_refinement(
    tmp_path: Path, width: int, owners: int, modules: int, physical: bool
) -> None:
    source = tmp_path / "wide.py"
    body = [HEADER, _writer_rules(64, conditional=True)]
    for ordinal in range(modules):
        body.append(
            f"@ac.module\ndef Top{ordinal}(p: ac.bits[{width}], data: ac.u8) -> Out:\n"
        )
        for owner in range(owners):
            body.append(f"    v{owner}: ac.u8 = 0\n")
            body.append(f"    put{2 * owner}(v{owner}, data, p == 0)\n")
            body.append(f"    put{2 * owner + 1}(v{owner}, data, p == 1)\n")
        body.append("    return Out(value=v0)\n")
    source.write_text("".join(body), encoding="utf-8")
    unit = tmp_path / "unit"
    _ok(
        _cli(
            "compile",
            "-c",
            str(source),
            "--source-root",
            str(tmp_path),
            "--package-prefix",
            "checks",
            "-o",
            str(unit),
        )
    )
    graph = tmp_path / "saved"
    _ok(
        _cli(
            "link",
            str(unit),
            "--target",
            "gfir",
            "--top",
            "checks.wide.Top0",
            "-o",
            str(graph),
        )
    )
    graph_before = _files(graph)
    assert b"gfir.module @checks.wide.Top1" not in b"".join(graph_before.values())
    final = tmp_path / "final.ac"
    result = _cli(
        "link", "--from-gfir", str(graph), "--target", "final", "-o", str(final)
    )
    assert _files(graph) == graph_before
    if physical:
        _ok(result)
        assert final.is_file()
    else:
        assert result.returncode == 1
        assert "work budget" in result.stderr
        assert not final.exists()
