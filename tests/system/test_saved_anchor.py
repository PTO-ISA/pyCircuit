"""Saved Structured GFIR survives relocation and retains independent execution."""

from __future__ import annotations

import hashlib
import json
import os
import shutil

import pytest
from test_source_system_execution import (
    FIXTURE,
    _bundle,
    _cli,
    _compile,
    _ok,
    _records,
    _run,
)

pytestmark = pytest.mark.system
TOP = "checks.method_nominal_bench.ExerciseNominalMethods"


def _tree(directory):
    return {
        str(path.relative_to(directory)): path.read_bytes()
        for path in directory.rglob("*")
        if path.is_file()
    }


def _publish(tmp_path, *, remove_sources=True):
    source = tmp_path / "source"
    source.mkdir()
    for filename in ("method_nominal_provider.py", "method_nominal_bench.py"):
        shutil.copy2(FIXTURE / filename, source)
    provider, consumer = tmp_path / "provider", tmp_path / "consumer"
    _ok(_compile(source, "method_nominal_provider.py", provider, ir="sac"))
    # Consumer capture receives only the admitted interface, never provider code.
    (source / "method_nominal_provider.py").unlink()
    receipt = json.loads((provider / "unit.json").read_text())
    body = provider / receipt["files"]["body"]
    hidden = tmp_path / "hidden-body.sac"
    body.rename(hidden)
    try:
        _ok(_compile(source, "method_nominal_bench.py", consumer, [provider], ir="sac"))
    finally:
        hidden.rename(body)
    unit_bytes = (_tree(provider), _tree(consumer))
    package, duplicate = tmp_path / "gfir", tmp_path / "duplicate"
    for output, units in (
        (package, (provider, consumer)),
        (duplicate, (consumer, provider)),
    ):
        _ok(
            _cli(
                "link",
                "--ir",
                "structured",
                *(str(unit) for unit in units),
                "--top",
                TOP,
                "--target",
                "gfir",
                "-o",
                str(output),
            )
        )
    assert _tree(package) == _tree(duplicate)
    assert unit_bytes == (_tree(provider), _tree(consumer))
    manifest = json.loads((package / "gfir.json").read_text())
    assert {row["source"]["path"] for row in manifest["sources"]} == {
        "method_nominal_provider.py",
        "method_nominal_bench.py",
    }
    design = (package / manifest["design"]["path"]).read_text()
    assert "gfir.method @advance" in design
    assert 'gfir.call @owner["advance"]' in design
    if remove_sources:
        for directory in (source, provider, consumer):
            shutil.rmtree(directory)
    return package


@pytest.fixture
def saved_gfir(tmp_path):
    return _publish(tmp_path)


@pytest.mark.skipif(os.name == "nt", reason='Windows filenames cannot contain "')
def test_saved_gfir_roundtrip_with_escaped_source_owner_paths(tmp_path):
    _publish(tmp_path, remove_sources=False)
    source = tmp_path / "source"
    units = [tmp_path / "provider", tmp_path / "consumer"]
    for index, filename in enumerate(('a".py', "a-.py")):
        # These are real independently compiled source units, not fabricated
        # provenance rows. Empty headers retain an admitted interface owner.
        (source / filename).write_text("# Empty source interface owner.\n")
        unit = tmp_path / f"empty-{index}"
        _ok(_compile(source, filename, unit, ir="sac"))
        units.append(unit)
    directory = tmp_path / "escaped-gfir"
    _ok(
        _cli(
            "link",
            "--ir",
            "structured",
            *(str(unit) for unit in units),
            "--top",
            TOP,
            "--target",
            "gfir",
            "-o",
            str(directory),
        )
    )
    manifest = json.loads((directory / "gfir.json").read_text())
    paths = [row["source"]["path"] for row in manifest["sources"]]
    assert paths == [
        "a-.py",
        'a".py',
        "method_nominal_bench.py",
        "method_nominal_provider.py",
    ]
    before = _tree(directory)
    for path in (source, *units):
        shutil.rmtree(path)
    _ok(
        _run(
            [
                os.environ["PYCIRCUIT_LINKER"],
                "--design",
                str(directory),
                "--verify-only",
            ]
        )
    )
    _ok(_cli("link", "--from-gfir", str(directory), "--verify-only"))
    final = tmp_path / "escaped-final.ac"
    _ok(
        _cli(
            "link",
            "--from-gfir",
            str(directory),
            "--target",
            "final",
            "-o",
            str(final),
        )
    )
    assert 'ac.stage = "final"' in final.read_text()
    assert "ac.source_units" in final.read_text()
    assert _tree(directory) == before


def test_portable_gfir_refines_and_executes_with_original_rollback_oracle(
    tmp_path, saved_gfir
):
    relocated = tmp_path / "relocated" / "portable"
    shutil.copytree(saved_gfir, relocated)
    shutil.rmtree(saved_gfir)
    original = _tree(relocated)
    parent_before = sorted(relocated.parent.iterdir())
    _ok(_cli("link", "--from-gfir", str(relocated), "--verify-only"))
    assert sorted(relocated.parent.iterdir()) == parent_before
    final = tmp_path / "from-gfir.ac"
    _ok(
        _cli(
            "link",
            "--from-gfir",
            str(relocated),
            "--target",
            "final",
            "-o",
            str(final),
        )
    )
    assert _tree(relocated) == original
    assert 'ac.stage = "final"' in final.read_text()
    assert "ac.source_units" in final.read_text()
    digest = hashlib.sha256(final.read_bytes()).hexdigest()
    transcripts = []
    expected = {
        "nominal first": [(7, 16, 6, 0), (10, 19, 9, 0), (13, 22, 12, 0)],
        "nominal second": [(10, 6, 8, 5), (13, 9, 11, 5), (16, 12, 14, 5)],
        "nominal old": [(5, 5), (8, 5), (11, 5)],
    }
    for target in ("cpp", "verilog"):
        root = tmp_path / target
        root.mkdir()
        binary = _bundle(final, root, target)
        for workers in (1, 2) if target == "cpp" else (1,):
            arguments = (
                ["--cycles", "3", "--workers", str(workers)]
                if target == "cpp"
                else ["+cycles=3"]
            )
            rows = _records(_ok(_run([str(binary), *arguments], timeout=30)))
            for event, values in expected.items():
                selected = [
                    row
                    for row in rows
                    if row["kind"] == "log" and row["spec"]["event"] == event
                ]
                assert [
                    tuple(int(value["value"]) for value in row["values"])
                    for row in selected
                ] == [value for value in values for _ in range(2)]
                assert [
                    (int(row["evaluation_epoch"]), int(row["commit_epoch"]))
                    for row in selected
                ] == [(epoch, epoch + 1) for epoch in range(6)]
            transcript = [row for row in rows if row["kind"] != "result"]
            assert not any(
                row.get("spec", {}).get("event") == "nominal suppressed" for row in rows
            )
            transcripts.append(transcript)
            arguments = (
                ["--cycles", "4", "--workers", str(workers)]
                if target == "cpp"
                else ["+cycles=4"]
            )
            failure = _run([str(binary), *arguments], timeout=30)
            assert failure.returncode != 0
            failed_rows = _records(failure.stdout)
            assert [row for row in failed_rows if row["kind"] != "result"] == transcript
            terminal = [row for row in failed_rows if row["kind"] == "result"]
            if terminal:
                assert len(terminal) == 1 and terminal[0]["status"] == "FAILED"
                assert int(terminal[0]["epoch_time"]) == 6
                gauge = [
                    row
                    for row in terminal[0]["statistics"]
                    if row["name"] == "nominal count"
                ]
                assert len(gauge) == 1 and int(gauge[0]["value"]) == 14
                assert int(gauge[0]["last_update"]["time"]) == 6
            else:
                assert "check failed at epoch 6" in failure.stdout + failure.stderr
    assert transcripts[0] == transcripts[1] == transcripts[2]
    assert hashlib.sha256(final.read_bytes()).hexdigest() == digest
    assert _tree(relocated) == original


@pytest.mark.parametrize(
    "mutation,diagnostic",
    [
        ("root", "structured design does not match"),
        ("owner", "source owners do not match"),
        ("design", "structured design does not match"),
        ("missing-design", "structured program file set is not closed"),
        ("extra-file", "structured program file set is not closed"),
    ],
)
def test_mutated_gfir_rejects_in_public_and_native_loaders_without_replacement(
    tmp_path, saved_gfir, mutation, diagnostic
):
    final = tmp_path / "final.ac"
    _ok(
        _cli(
            "link",
            "--from-gfir",
            str(saved_gfir),
            "--target",
            "final",
            "-o",
            str(final),
        )
    )
    original = final.read_bytes()
    bad = tmp_path / "bad"
    shutil.copytree(saved_gfir, bad)
    manifest_path = bad / "gfir.json"
    manifest = json.loads(manifest_path.read_text())
    design = bad / manifest["design"]["path"]
    if mutation == "root":
        manifest["root"] = "@checks.Missing"
    elif mutation == "owner":
        manifest["sources"].pop()
    elif mutation == "design":
        design.write_bytes(design.read_bytes() + b"\n")
    elif mutation == "missing-design":
        design.unlink()
    else:
        (bad / "unlisted.ac").write_text("unlisted")
    manifest_path.write_text(json.dumps(manifest))
    result = _cli(
        "link",
        "--from-gfir",
        str(bad),
        "--target",
        "final",
        "-o",
        str(final),
        "--replace",
    )
    assert result.returncode != 0 and "Traceback" not in result.stderr
    assert diagnostic in result.stderr
    assert final.read_bytes() == original
    result = _run(
        [os.environ["PYCIRCUIT_LINKER"], "--design", str(bad), "--verify-only"]
    )
    assert result.returncode != 0
    assert diagnostic in result.stderr


@pytest.mark.parametrize(
    "extra",
    [
        ("--top", TOP),
        ("--target", "final"),
        ("--reset-semantics", "strict"),
        ("--parameters", "absent.json"),
    ],
)
def test_saved_gfir_verification_rejects_rebinding_options(tmp_path, saved_gfir, extra):
    before = _tree(saved_gfir)
    result = _cli("link", "--from-gfir", str(saved_gfir), "--verify-only", *extra)
    assert result.returncode != 0 and "Traceback" not in result.stderr
    assert _tree(saved_gfir) == before
