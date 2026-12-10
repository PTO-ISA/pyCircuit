"""Final-only provenance and source ownership on the public IR routes."""

from __future__ import annotations

import ast
import json
import shutil
import subprocess
from pathlib import Path
from typing import Any

import pytest
import test_public_emit as public

pytestmark = pytest.mark.system
SOURCES = {
    "types.py": "import pycircuit as ac\n@ac.struct\nclass Word:\n    data: ac.u8\n@ac.struct\nclass UnusedWord:\n    data: ac.u4\n@ac.struct\nclass _PrivateWord:\n    data: ac.u3\n",
    "child.py": "from pycircuit import module, rule\n@module\ndef Child(value: bool) -> bool:\n    @rule\n    def forward() -> bool:\n        return value\n    return forward\n",
    "design_top.py": 'from source_public.child import Child\nfrom pycircuit import module\n@module\ndef DesignTop(value: bool) -> {"left": bool, "right": bool}:\n    left = Child(value)\n    right = Child(value)\n    return {"left": left, "right": right}\n',
    "empty.py": '"""An empty provenance unit."""\n',
    "子.py": '"""An empty unit with a Unicode source path."""\n',
    "facade/__init__.py": "from source_public.types import Word as Word\n",
}


def _origin(symbol, components):
    path = ", ".join(
        (
            '{kind = "field", name = "' + value + '"}'
            if kind == "field"
            else f'{{kind = "index", value = {value} : i64}}'
        )
        for kind, value in components
    )
    return f"{{expansion = [], site = {{ast_path = [{path}], definition = @{symbol}}}}}"


def _expected_origins(filename):
    # Positions, names and paths come from source AST only, never emitted IR.
    expected = []
    for index, node in enumerate(ast.parse(SOURCES[filename]).body):
        if not isinstance(node, ast.FunctionDef | ast.ClassDef):
            continue
        symbol = f"source_public.{Path(filename).stem}.{node.name}"
        path = [("field", "body"), ("index", index)]
        operation = "ac.struct" if isinstance(node, ast.ClassDef) else "ac.module"
        expected.append(
            (
                operation,
                _origin(symbol, path),
                f'loc("{filename}":{node.lineno}:{node.col_offset + 1})',
            )
        )
        if isinstance(node, ast.FunctionDef):
            rules = {
                statement.name: statement
                for statement in node.body
                if isinstance(statement, ast.FunctionDef)
            }
            for ordinal, statement in enumerate(node.body):
                nested = path + [("field", "body"), ("index", ordinal)]
                if isinstance(statement, ast.Assign) and isinstance(
                    statement.value, ast.Call
                ):
                    site = statement.value
                    expected.append(
                        (
                            "ac.instance",
                            _origin(symbol, nested + [("field", "value")]),
                            f'loc("{filename}":{site.lineno}:{site.col_offset + 1})',
                        )
                    )
                elif isinstance(statement, ast.FunctionDef) and statement.name in rules:
                    # The autonomous declaration is the registration site.
                    declaration = statement
                    expected.append(
                        (
                            "ac.rule",
                            _origin(symbol, nested),
                            f'loc("{filename}":{declaration.lineno}:{declaration.col_offset + 1})',
                        )
                    )
    return sorted(expected)


def _compile_saved_final(tmp_path, sources, imports, *, readback=False):
    source = tmp_path / "source"
    source.mkdir()
    units = tmp_path / "published" / "units"
    units.mkdir(parents=True)
    directories = {}
    for name, contents in sources.items():
        file = source / name
        file.parent.mkdir(parents=True, exist_ok=True)
        file.write_text(contents, encoding="utf-8")
        directory = units / (
            "facade" if name.startswith("facade/") else Path(name).stem
        )
        command = [
            "compile",
            "-c",
            str(file),
            "--source-root",
            str(source),
            "--package-prefix",
            "source_public",
            "-o",
            str(directory),
        ]
        for provider in imports.get(name, ()):
            command += ["-I", str(directories[provider])]
        public._cli(*command)
        directories[name] = directory
    final = tmp_path / "published" / "final.ac"
    output = final.parent / "gfir" if readback else final
    public._cli(
        "link",
        "--target",
        "gfir" if readback else "final",
        *(str(directory) for directory in directories.values()),
        "--top",
        "source_public.design_top.DesignTop",
        "-o",
        str(output),
    )
    shutil.rmtree(source)
    shutil.rmtree(units)
    if readback:
        public._cli(
            "link", "--from-gfir", str(output), "--target", "final", "-o", str(final)
        )
    return final


def _compile_ast_fixture(tmp_path, *, extended=False, readback=False):
    names = SOURCES if extended else ("types.py", "child.py", "design_top.py")
    return _compile_saved_final(
        tmp_path,
        {name: SOURCES[name] for name in names},
        {"design_top.py": ("child.py",), "facade/__init__.py": ("types.py",)},
        readback=readback,
    )


def _compile_structured_closure(tmp_path, child="child.py", *, extended=False):
    sources = {
        "types.py": SOURCES["types.py"],
        child: "from source_public.types import Word\n"
        + SOURCES["child.py"].replace("bool", "Word"),
        "design_top.py": f"""from source_public.{Path(child).stem} import Child
from source_public.types import Word
from pycircuit import module
@module
def DesignTop(value: Word) -> {{"left": Word, "right": Word}}:
    left = Child(value)
    right = Child(value)
    return {{"left": left, "right": right}}
""",
    }
    if extended:
        for name in ("empty.py", "子.py", "facade/__init__.py"):
            sources.setdefault(name, SOURCES[name])
    return _compile_saved_final(
        tmp_path,
        sources,
        {
            child: ("types.py",),
            "design_top.py": ("types.py", child),
            "facade/__init__.py": ("types.py",),
        },
    )


def _collect(final: Path, target: str) -> dict[str, Any]:
    command = [
        str(public._native() / "bin/pycircuit-emit"),
        str(final),
        "--target",
        target,
    ]
    result = subprocess.run(
        command,
        text=True,
        capture_output=True,
        check=False,
        timeout=180,
        env=public._environment(),
    )
    assert result.returncode == 0, f"{command!r}\n{result.stderr}"
    return json.loads(result.stdout)


def _map_rows(payload: dict[str, Any]) -> dict[str, dict[str, Any]]:
    rows = payload["source_maps"]
    result = {}
    expected_paths = {
        "facade/__init__.py": "sources/source_public/facade/__init__.source-map.json",
        "子.py": "sources/source_public/子.source-map.json",
    }
    for row in rows:
        value = json.loads(row["text"])
        source = value["source"]
        assert row["source"] == source
        expected_path = expected_paths.get(
            source["path"],
            f"sources/source_public/{Path(source['path']).stem}.source-map.json",
        )
        assert row["path"] == expected_path
        assert source["path"] not in result
        result[source["path"]] = value
    return result


@pytest.mark.parametrize("readback", [False, True], ids=["direct", "saved-gfir"])
def test_native_maps_inventory_exact_final_origins_for_both_targets(
    tmp_path: Path, readback: bool
) -> None:
    final = _compile_ast_fixture(tmp_path, readback=readback)
    cpp_maps, rtl_maps = (
        _map_rows(_collect(final, "cpp")),
        _map_rows(_collect(final, "verilog")),
    )
    expected_sources = {"types.py", "child.py", "design_top.py"}
    assert cpp_maps.keys() == rtl_maps.keys() == expected_sources
    for filename in expected_sources:
        expected = _expected_origins(filename)
        for actual in (cpp_maps[filename], rtl_maps[filename]):
            assert [
                (r["operation"], r["origin"], r["location"]) for r in actual["origins"]
            ] == expected
        assert cpp_maps[filename]["source"] == rtl_maps[filename]["source"]
    placements = [
        r
        for r in cpp_maps["design_top.py"]["origins"]
        if r["operation"] == "ac.instance"
    ]
    assert len(placements) == 2
    assert sum(name == "child.py" for name in cpp_maps) == 1
    assert (
        len(
            [
                r
                for r in cpp_maps["child.py"]["origins"]
                if r["operation"] == "ac.module"
            ]
        )
        == 1
    )
    assert rtl_maps["types.py"]["generated_files"] == []
    assert cpp_maps["types.py"]["generated_files"] == [
        "sources/source_public/types.hpp"
    ]


@pytest.mark.parametrize("readback", [False, True], ids=["direct", "saved-gfir"])
def test_final_maps_cover_empty_facade_unicode_and_private_unused_units(
    tmp_path: Path, readback: bool
) -> None:
    final = _compile_ast_fixture(tmp_path, extended=True, readback=readback)
    cpp_maps, rtl_maps = (
        _map_rows(_collect(final, "cpp")),
        _map_rows(_collect(final, "verilog")),
    )
    expected = {
        "child.py",
        "design_top.py",
        "types.py",
        "empty.py",
        "子.py",
        "facade/__init__.py",
    }
    assert cpp_maps.keys() == rtl_maps.keys() == expected
    for filename in ("empty.py", "子.py", "facade/__init__.py"):
        assert cpp_maps[filename]["origins"] == rtl_maps[filename]["origins"] == []
        assert rtl_maps[filename]["generated_files"] == []
    for filename in ("types.py", "empty.py", "子.py", "facade/__init__.py"):
        stem = (
            "facade/__init__" if filename.startswith("facade/") else Path(filename).stem
        )
        assert cpp_maps[filename]["generated_files"] == [
            f"sources/source_public/{stem}.hpp"
        ]
        assert rtl_maps[filename]["generated_files"] == []
    expected_types = _expected_origins("types.py")
    assert [
        (r["operation"], r["origin"], r["location"])
        for r in cpp_maps["types.py"]["origins"]
    ] == expected_types
    assert cpp_maps["types.py"]["origins"] == rtl_maps["types.py"]["origins"]


def test_structured_saved_maps_inventory_state_and_rule_effect_sites(tmp_path: Path):
    source = """import pycircuit as ac

@ac.system
def DesignTop():
    count: ac.u4 = 0

    @ac.rule
    def tick() -> None:
        if count != 0:
            assert count < 10, "branch check"
            ac.log("info", "branch value", count)
        assert count < 10, "rule check"
        ac.log("info", "rule value", count)
        count = count + 1
"""
    final = _compile_saved_final(tmp_path, {"design_top.py": source}, {}, readback=True)
    symbol = "source_public.design_top.DesignTop"
    module = ast.parse(source).body[1]
    state, rule = module.body
    branch, check, observation, _ = rule.body
    guarded_check, guarded_observation = branch.body
    module_path = [("field", "body"), ("index", 1)]
    rule_path = module_path + [("field", "body"), ("index", 1)]
    branch_path = rule_path + [("field", "body"), ("index", 0)]
    authored = [
        ("ac.module", module, module_path),
        ("ac.instance", state, module_path + [("field", "body"), ("index", 0)]),
        ("ac.rule", rule, rule_path),
        ("ac.expect", guarded_check, branch_path + [("field", "body"), ("index", 0)]),
        (
            "ac.observe",
            guarded_observation,
            branch_path + [("field", "body"), ("index", 1)],
        ),
        ("ac.expect", check, rule_path + [("field", "body"), ("index", 1)]),
        ("ac.observe", observation, rule_path + [("field", "body"), ("index", 2)]),
    ]

    def location(operation: str, node: ast.stmt) -> str:
        start = f"{node.lineno}:{node.col_offset + 1}"
        if operation in {"ac.expect", "ac.observe"}:
            assert node.end_lineno == node.lineno and node.end_col_offset is not None
            return f'loc("design_top.py":{start} to :{node.end_col_offset + 1})'
        return f'loc("design_top.py":{start})'

    expected = sorted(
        (operation, _origin(symbol, path), location(operation, node))
        for operation, node, path in authored
    )
    for target in ("cpp", "verilog"):
        origins = _map_rows(_collect(final, target))["design_top.py"]["origins"]
        assert [
            (row["operation"], row["origin"], row["location"]) for row in origins
        ] == expected


@pytest.mark.parametrize("child", ["child.py", "子.py"])
def test_structured_final_maps_attribute_live_sources_and_placements(
    tmp_path: Path, child: str
) -> None:
    final = _compile_structured_closure(tmp_path, child)
    cpp_maps, rtl_maps = (
        _map_rows(_collect(final, "cpp")),
        _map_rows(_collect(final, "verilog")),
    )
    assert cpp_maps.keys() == rtl_maps.keys() == {child, "design_top.py", "types.py"}
    for name in cpp_maps:
        assert (
            cpp_maps[name]["source"]
            == rtl_maps[name]["source"]
            == {
                "package": "source_public",
                "path": name,
            }
        )
        assert cpp_maps[name]["origins"] == rtl_maps[name]["origins"]
    for name in (child, "design_top.py"):
        stem = f"sources/source_public/{Path(name).stem}"
        assert cpp_maps[name]["generated_files"] == [stem + ".cpp", stem + ".hpp"]
        assert rtl_maps[name]["generated_files"] == [stem + ".v"]
    assert cpp_maps["types.py"]["generated_files"] == [
        "sources/source_public/types.hpp"
    ]
    assert rtl_maps["types.py"]["generated_files"] == []
    placements = [
        row["origin"]
        for row in cpp_maps["design_top.py"]["origins"]
        if row["operation"] == "ac.instance"
    ]
    assert len(placements) == len(set(placements)) == 2
    assert not any(
        row["operation"] == "ac.instance" for row in cpp_maps[child]["origins"]
    )


def test_structured_final_maps_cover_empty_facade_and_unicode_owners(
    tmp_path: Path,
) -> None:
    final = _compile_structured_closure(tmp_path, extended=True)
    cpp_maps, rtl_maps = (
        _map_rows(_collect(final, "cpp")),
        _map_rows(_collect(final, "verilog")),
    )
    assert cpp_maps.keys() == rtl_maps.keys() == SOURCES.keys()
    for name in ("empty.py", "子.py", "facade/__init__.py"):
        assert cpp_maps[name]["origins"] == rtl_maps[name]["origins"] == []
        assert cpp_maps[name]["generated_files"] == [
            f"sources/source_public/{Path(name).with_suffix('').as_posix()}.hpp"
        ]
        assert rtl_maps[name]["generated_files"] == []


@pytest.mark.parametrize("readback", [False, True], ids=["direct", "saved-gfir"])
def test_removed_facade_inventory_is_not_historical_authentication(
    tmp_path: Path, readback: bool
) -> None:
    # A subsequently changed native final cannot authenticate a deleted
    # otherwise unreferenced source envelope.
    from test_enum_source_units import _generic, _replace_attribute, _value_span

    final = _compile_ast_fixture(tmp_path, extended=True, readback=readback)
    text = _generic(final, tmp_path / "generic.mlir")
    start, end = _value_span(text, "ac.source_units")
    inventory = text[start:end]
    row = '{package = "source_public", path = "facade/__init__.py"}'
    assert inventory.count(row) == 1
    inventory = (
        inventory.replace(row + ", ", "", 1)
        if row + ", " in inventory
        else inventory.replace(", " + row, "", 1)
    )
    changed = tmp_path / "changed-native.ac"
    changed.write_text(
        _replace_attribute(text, "ac.source_units", inventory), encoding="utf-8"
    )
    for target in ("cpp", "verilog"):
        payload = _collect(changed, target)
        observed = {item["source"]["path"] for item in payload["source_maps"]}
        assert observed == set(SOURCES) - {"facade/__init__.py"}
