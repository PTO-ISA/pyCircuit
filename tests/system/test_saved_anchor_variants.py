"""Saved Structured GFIR preserves provider identity and compact storage."""

from __future__ import annotations

import hashlib
import json
import re
import shutil

import pytest
from test_public_emit import _tree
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


def _refine_and_observe(package, root, event, expected):
    before = _tree(package)
    _ok(_cli("link", "--from-gfir", str(package), "--verify-only"))
    final = root / "final.ac"
    _ok(
        _cli("link", "--from-gfir", str(package), "--target", "final", "-o", str(final))
    )
    digest = hashlib.sha256(final.read_bytes()).hexdigest()
    transcripts = []
    for target in ("cpp", "verilog"):
        build = root / target
        build.mkdir()
        binary = _bundle(final, build, target)
        for workers in (1, 2) if target == "cpp" else (1,):
            args = (
                ["--cycles", str(len(expected)), "--workers", str(workers)]
                if target == "cpp"
                else [f"+cycles={len(expected)}"]
            )
            records = _records(_ok(_run([str(binary), *args], timeout=30)))
            logs = [
                row
                for row in records
                if row["kind"] == "log" and row["spec"]["event"] == event
            ]
            assert [
                tuple(int(value["value"]) for value in row["values"]) for row in logs
            ] == [value for value in expected for _ in range(2)]
            assert [int(row["evaluation_epoch"]) for row in logs] == list(
                range(2 * len(expected))
            )
            transcripts.append([row for row in records if row["kind"] != "result"])
    assert transcripts[0] == transcripts[1] == transcripts[2]
    assert hashlib.sha256(final.read_bytes()).hexdigest() == digest
    assert _tree(package) == before
    return final


def test_saved_read_and_write_keep_one_provider_definition(tmp_path):
    source = tmp_path / "source"
    source.mkdir()
    for filename in (
        "anchor_variant_provider.py",
        "anchor_variant_read.py",
        "anchor_variant_write.py",
    ):
        shutil.copy2(FIXTURE / filename, source)
    provider = tmp_path / "provider"
    _ok(_compile(source, "anchor_variant_provider.py", provider, ir="sac"))
    provider_bytes = _tree(provider)
    provider_receipt = json.loads((provider / "unit.json").read_text())
    provider_body = provider / provider_receipt["files"]["body"]
    # Both consumers compile against the same immutable provider interface.
    (source / "anchor_variant_provider.py").unlink()
    hidden_body = tmp_path / "hidden-body.sac"
    provider_body.rename(hidden_body)
    consumers = []
    try:
        for kind in ("read", "write"):
            consumer = tmp_path / (kind + "-unit")
            _ok(
                _compile(
                    source, f"anchor_variant_{kind}.py", consumer, [provider], ir="sac"
                )
            )
            consumers.append(consumer)
    finally:
        hidden_body.rename(provider_body)
    packages = []
    signatures = []
    for kind, top, consumer in zip(
        ("read", "write"), ("ReadCounter", "WriteCounter"), consumers, strict=True
    ):
        package = tmp_path / (kind + "-structured")
        _ok(
            _cli(
                "link",
                str(provider),
                str(consumer),
                "--top",
                f"checks.anchor_variant_{kind}.{top}",
                "--ir",
                "structured",
                "--target",
                "gfir",
                "-o",
                str(package),
            )
        )
        assert _tree(provider) == provider_bytes
        manifest = json.loads((package / "gfir.json").read_text())
        assert (
            manifest["sources"].count(
                {"source": {"package": "checks", "path": "anchor_variant_provider.py"}}
            )
            == 1
        )
        assembly_bytes = (package / "design.gfir.mlir").read_bytes()
        assert (
            manifest["design"]["sha256"] == hashlib.sha256(assembly_bytes).hexdigest()
        )
        assembly = assembly_bytes.decode("utf-8")
        signatures.extend(
            line
            for line in assembly.splitlines()
            if "gfir.module @checks.anchor_variant_provider.Counter(" in line
        )
        assert assembly.count("gfir.var @count ") == 1
        assert 'gfir.call @owner["read"]' in assembly
        assert ('gfir.call @owner["add"]' in assembly) == (kind == "write")
        packages.append(package)
    assert len(signatures) == 2 and signatures[0] == signatures[1]
    assert _tree(provider) == provider_bytes
    for directory in (source, provider, *consumers):
        shutil.rmtree(directory)
    for kind, package, expected in zip(
        ("read", "write"),
        packages,
        ([(7,), (7,), (7,)], [(7, 10, 7), (10, 13, 7), (13, 16, 7)]),
        strict=True,
    ):
        root = tmp_path / (kind + "-reload")
        root.mkdir()
        portable = root / "portable"
        shutil.copytree(package, portable)
        shutil.rmtree(package)
        _refine_and_observe(portable, root, "anchor " + kind, expected)


def test_saved_gfir_keeps_table_state_compact_through_refinement(tmp_path):
    source = tmp_path / "source"
    source.mkdir()
    filename = "anchor_collection_bench.py"
    shutil.copy2(FIXTURE / filename, source)
    unit = tmp_path / "unit"
    _ok(_compile(source, filename, unit, ir="sac"))
    package = tmp_path / "structured"
    _ok(
        _cli(
            "link",
            str(unit),
            "--top",
            "checks.anchor_collection_bench.ExerciseAnchorCollection",
            "--ir",
            "structured",
            "--target",
            "gfir",
            "-o",
            str(package),
        )
    )
    body = (package / "design.gfir.mlir").read_text()
    assert body.count("gfir.module ") == 1
    states = [line for line in body.splitlines() if "gfir.var " in line]
    assert len(states) == 2  # One four-lane state plus the scalar position.
    table_states = [line for line in states if "gfir.var @rows " in line]
    assert len(table_states) == 1
    assert re.search(r"!ac.table<\[.*#ac.math_int<4>", table_states[0])
    shutil.rmtree(source)
    shutil.rmtree(unit)
    root = tmp_path / "reload"
    root.mkdir()
    portable = root / "portable"
    shutil.copytree(package, portable)
    shutil.rmtree(package)
    expected = [
        (0, 2, 5, 2, 2, 2),
        (1, 2, 5, 5, 2, 2),
        (2, 2, 5, 5, 5, 2),
        (3, 2, 5, 5, 5, 5),
        (0, 5, 8, 5, 5, 5),
        (1, 5, 8, 8, 5, 5),
        (2, 5, 8, 8, 8, 5),
        (3, 5, 8, 8, 8, 8),
    ]
    final = _refine_and_observe(portable, root, "anchor collection", expected)
    final_collections = [
        line for line in final.read_text().splitlines() if '"ac.collection"(' in line
    ]
    assert len(final_collections) == 1
    assert 'instance_name = "rows"' in final_collections[0]
    assert re.search(
        r"shape = \[.*#ac.math_int<4>.*\], type_arguments", final_collections[0]
    )
