"""Exercise public Queue configuration and capacity checks."""

from pathlib import Path

import pytest
from test_source_system_execution import _cli, _compile, _ok

pytestmark = pytest.mark.system

MAX_I64 = (1 << 63) - 1
MAX_U64 = (1 << 64) - 1


def _source(
    directory: Path,
    depth: int | str,
    latency: int | str,
    *,
    payload: str = "u1",
    unused: bool = False,
) -> Path:
    directory.mkdir()
    spare = ""
    if unused:
        spare = f"    spare = ac.queue[ac.u1](depth={depth}, latency={latency})\n"
        depth, latency = 1, 1
    (directory / "unit.py").write_text(
        "import pycircuit as ac\n\n"
        "@ac.module\n"
        f"def Top(v: ac.u1, data: ac.{payload}, take: ac.u1) "
        f"-> tuple[ac.u1, ac.u1, ac.{payload}]:\n"
        f"{spare}"
        f"    ready, valid, head = ac.queue[ac.{payload}]"
        f"(v, data, take, depth={depth}, latency={latency})\n"
        "    return ready, valid, head\n",
        encoding="utf-8",
    )
    return directory / "unit"


def _saved(directory: Path, unit: Path) -> Path:
    _ok(_compile(directory, "unit.py", unit))
    saved = directory / "saved"
    _ok(
        _cli(
            "link",
            str(unit),
            "--top",
            "checks.unit.Top",
            "--target",
            "gfir",
            "-o",
            str(saved),
        )
    )
    return saved


def _final(saved: Path, final: Path):
    return _cli(
        "link", "--from-gfir", str(saved), "--target", "final", "-o", str(final)
    )


@pytest.mark.parametrize("latency", [MAX_I64, MAX_I64 + 1, MAX_U64])
def test_queue_latency_passes_both_saved_ir_boundaries(
    tmp_path: Path, latency: int
) -> None:
    directory = tmp_path / "source"
    unit = _source(directory, 1, f"({latency} + 0)")
    saved = _saved(directory, unit)
    suffix = " : ui64" if latency > MAX_I64 else ""
    assert f"latency {latency}{suffix} policy" in (unit / "unit.acir").read_text(
        encoding="utf-8"
    )
    kind = "ui64" if suffix else "i64"
    assert f"latency = {latency} : {kind}" in (saved / "design.gfir.mlir").read_text(
        encoding="utf-8"
    )
    final = directory / "final.ac"
    _ok(_final(saved, final))
    for target, extension, literal in (
        ("cpp", "*.hpp", f"{latency}ULL"),
        ("verilog", "*.v", f"64'd{latency}"),
    ):
        output = directory / target
        _ok(_cli("emit", str(final), "--target", target, "-o", str(output)))
        assert any(
            literal in path.read_text(encoding="utf-8")
            for path in output.rglob(extension)
        )


@pytest.mark.parametrize(
    ("field", "operand", "diagnostic"),
    [
        ("depth", "0", "must be positive and fit u64"),
        ("latency", "0", "must be positive and fit u64"),
        ("latency", "(0 - 1)", "must be positive and fit u64"),
        ("depth", str(MAX_U64 + 1), "must be positive and fit u64"),
        ("latency", str(MAX_U64 + 1), "must be positive and fit u64"),
        ("depth", "True", "requires a static integer"),
        ("latency", "False", "requires a static integer"),
    ],
)
def test_invalid_queue_configuration_fails_before_source_publication(
    tmp_path: Path, field: str, operand: str, diagnostic: str
) -> None:
    directory = tmp_path / "source"
    unit = _source(
        directory,
        operand if field == "depth" else 3,
        operand if field == "latency" else 1,
    )
    failed = _compile(directory, "unit.py", unit)
    assert failed.returncode == 1
    assert f"queue {field} {diagnostic}" in failed.stderr
    assert not unit.exists()


def test_native_sac_reader_rejects_zero_latency(tmp_path: Path) -> None:
    directory = tmp_path / "source"
    unit = _source(directory, 3, 1)
    _ok(_compile(directory, "unit.py", unit))
    source = unit / "unit.acir"
    assembly = source.read_text(encoding="utf-8")
    assert assembly.count("latency 1 policy") == 1
    source.write_text(
        assembly.replace("latency 1 policy", "latency 0 policy"), encoding="utf-8"
    )
    target = directory / "bad"
    rejected = _cli(
        "link",
        str(unit),
        "--top",
        "checks.unit.Top",
        "--target",
        "gfir",
        "-o",
        str(target),
    )
    assert rejected.returncode == 1
    assert "latency must be positive and fit u64" in rejected.stderr
    assert not target.exists()


@pytest.mark.parametrize(
    ("latency", "payload", "diagnostic"),
    [
        (65, "u1", "logical timing storage bit count overflows u64"),
        (3, "u1", "logical timing storage bit count overflows u64"),
        (2, "u1", "combined logical storage bit count overflows u64"),
        (1, "u13", "logical storage bit count overflows u64"),
    ],
    ids=["deadline-product", "timing-metadata", "combined-bits", "payload-bits"],
)
def test_queue_refinement_distinguishes_logical_overflows(
    tmp_path: Path, latency: int, payload: str, diagnostic: str
) -> None:
    directory = tmp_path / "source"
    saved = _saved(directory, _source(directory, MAX_I64, latency, payload=payload))
    final = directory / "final.ac"
    rejected = _final(saved, final)
    assert rejected.returncode == 1
    assert diagnostic in rejected.stderr
    assert not final.exists()


@pytest.mark.parametrize("unused", [False, True], ids=["observable", "unconsumed"])
def test_delayed_queue_capacity_is_checked_in_both_emitters(
    tmp_path: Path, unused: bool
) -> None:
    depth = MAX_I64 // 30
    for latency in (1, 2):
        directory = tmp_path / f"latency-{latency}"
        saved = _saved(directory, _source(directory, depth, latency, unused=unused))
        final = directory / "final.ac"
        _ok(_final(saved, final))
        for target in ("cpp", "verilog"):
            output = directory / target
            result = _cli("emit", str(final), "--target", target, "-o", str(output))
            if latency == 1:
                _ok(result)
            else:
                assert result.returncode == 1
                assert "the current Runtime object capacity" in result.stderr
                assert not output.exists()


def test_logical_maximum_depth_is_checked_at_the_target_boundary(
    tmp_path: Path,
) -> None:
    directory = tmp_path / "source"
    saved = _saved(directory, _source(directory, MAX_U64, 1))
    final = directory / "final.ac"
    _ok(_final(saved, final))
    assert f"depth = {MAX_U64} : ui64" in (saved / "design.gfir.mlir").read_text(
        encoding="utf-8"
    )
    for target in ("cpp", "verilog"):
        output = directory / target
        result = _cli("emit", str(final), "--target", target, "-o", str(output))
        assert result.returncode == 1
        assert "queue depth exceeds emitted signed 64-bit indexing" in result.stderr
        assert not output.exists()
