"""Source-owned C++ groups and publication survive final HWIR readback."""

from __future__ import annotations

import re
import shutil
from pathlib import Path

import pytest
import test_public_emit as public
import test_source_preview_workflow as preview

pytestmark = pytest.mark.system


@pytest.fixture(scope="module")
def saved_design(tmp_path_factory: pytest.TempPathFactory) -> tuple[Path, Path]:
    root = tmp_path_factory.mktemp("structured-source-parts")
    source = root / "source"
    shutil.copytree(preview.FIXTURE / "src", source)
    units = {}
    for name, imports in (
        ("types", ()),
        ("counter", ("types",)),
        ("design_top", ("types", "counter")),
    ):
        unit = root / name
        args = [
            "compile",
            "-c",
            str(source / f"{name}.py"),
            "--source-root",
            str(source),
            "--package-prefix",
            "preview",
            "--ir",
            "sac",
            "-o",
            str(unit),
        ]
        for provider in imports:
            args += ["-I", str(units[provider])]
        public._cli(*args)
        units[name] = unit
    finals = []
    for index, order in enumerate(
        (list(units.values()), list(reversed(units.values())))
    ):
        package = root / f"gfir-{index}"
        final = root / f"final-{index}.ac"
        public._cli(
            "link",
            *(str(unit) for unit in order),
            "--top",
            "preview.design_top.DesignTop",
            "--target",
            "gfir",
            "-o",
            str(package),
        )
        public._cli(
            "link", "--from-gfir", str(package), "--target", "final", "-o", str(final)
        )
        finals.append(final)
    shutil.rmtree(source)
    for unit in units.values():
        shutil.rmtree(unit)
    return tuple(finals)


def test_source_parts_preserve_ownership_and_repeatable_emission_after_unit_reorder(
    saved_design: tuple[Path, Path],
    tmp_path: Path,
) -> None:
    first, reversed_units = saved_design
    outputs = []
    for index, final in enumerate((first, first, reversed_units)):
        output = tmp_path / str(index)
        public._cli("emit", str(final), "--target", "cpp", "-o", str(output))
        outputs.append(output)
    assert preview._tree_bytes(outputs[0]) == preview._tree_bytes(outputs[1])
    assert preview._tree_bytes(outputs[0]) == preview._tree_bytes(outputs[2])

    groups = preview._group_map(preview._receipt(outputs[0], "cpp"))
    assert set(groups) == {"counter.py", "design_top.py", "types.py"}
    assert [name for name in groups["types.py"] if name.endswith(".cpp")] == []
    child_headers = [name for name in groups["counter.py"] if name.endswith(".hpp")]
    assert len(child_headers) == 1
    assert sum(path.endswith(".cpp") for path in groups["counter.py"]) == 1
    assert sum(path.endswith(".cpp") for path in groups["design_top.py"]) == 1
    assert child_headers[0] in preview._group_text(outputs[0], groups["design_top.py"])
    assert first.read_text(encoding="utf-8").count('instance_name = "count"') == 1


@pytest.mark.parametrize(
    ("mutation", "diagnostic"),
    [
        ("bad-stage", r"final|stage"),
        ("unsafe-source-owner", r"path|owner"),
        ("unresolved-root", r"entry|root|definition|callee|resolve"),
    ],
)
def test_source_parts_refuses_invalid_final_without_partial_bundle(
    saved_design: tuple[Path, Path],
    tmp_path: Path,
    mutation: str,
    diagnostic: str,
) -> None:
    original = saved_design[0]
    text = original.read_text(encoding="utf-8")
    if mutation == "bad-stage":
        before, after = 'ac.stage = "final"', 'ac.stage = "source"'
    elif mutation == "unsafe-source-owner":
        before, after = 'path = "counter.py"', 'path = "../counter.py"'
    else:
        before, after = (
            "entry = {callee = @preview.design_top.DesignTop",
            "entry = {callee = @preview.design_top.Unknown",
        )
    assert before in text
    invalid = tmp_path / f"{mutation}.ac"
    invalid.write_text(text.replace(before, after), encoding="utf-8")
    output = tmp_path / "published"
    public._cli("emit", str(original), "--target", "cpp", "-o", str(output))
    preserved = preview._tree_bytes(output)
    fresh = tmp_path / "fresh"
    for destination, replace in ((fresh, []), (output, ["--replace"])):
        result = public._cli(
            "emit",
            str(invalid),
            "--target",
            "cpp",
            "-o",
            str(destination),
            *replace,
            expected=1,
        )
        assert not result.stdout
        assert re.search(diagnostic, result.stderr, re.I)
    assert not fresh.exists()
    assert preview._tree_bytes(output) == preserved


def test_backend_bundles_refuse_a_shared_emitted_module_name(tmp_path: Path) -> None:
    paths = ("foo_bar.py", "foo.py")
    source = tmp_path / "source"
    source.mkdir()
    for path, name in zip(paths, ("Child", "bar_Child"), strict=True):
        (source / path).write_text(
            f"from pycircuit import module\n@module\ndef {name}(value: bool) -> bool:\n    return value\n",
            encoding="utf-8",
        )
    (source / "top.py").write_text(
        "from pycircuit import module\n"
        "from demo.foo_bar import Child as First\n"
        "from demo.foo import bar_Child as Second\n"
        '@module\ndef Top(a: bool, b: bool) -> {"left_out": bool, "right_out": bool}:\n'
        "    left = First(a)\n"
        "    right = Second(b)\n"
        '    return {"left_out": left, "right_out": right}\n',
        encoding="utf-8",
    )
    units = []
    for name in (*paths, "top.py"):
        output = tmp_path / Path(name).stem
        args = [
            "compile",
            "-c",
            str(source / name),
            "--source-root",
            str(source),
            "--package-prefix",
            "demo",
            "--ir",
            "sac",
            "-o",
            str(output),
        ]
        if name == "top.py":
            for provider in units:
                args += ["-I", str(provider)]
        public._cli(*args)
        units.append(output)
    final = tmp_path / "top.ac"
    public._cli(
        "link",
        *(str(unit) for unit in units),
        "--top",
        "demo.top.Top",
        "--target",
        "final",
        "-o",
        str(final),
    )
    for target in ("cpp", "verilog"):
        output = tmp_path / target
        emitted = public._cli(
            "emit",
            str(final),
            "--target",
            target,
            "-o",
            str(output),
            expected=1,
        )
        assert not emitted.stdout
        assert "emitted hardware name collision" in emitted.stderr
        assert not output.exists()
