"""Source-owned RTL groups and legalized value formals survive saved GFIR."""

from __future__ import annotations

import re
import shutil
from pathlib import Path

import pytest
import test_public_emit as public
import test_source_preview_workflow as preview
import test_source_system_execution as execution

pytestmark = pytest.mark.system


def _link_sources(
    directory: Path, files: list[tuple[str, tuple[str, ...]]], *, package: str, top: str
) -> Path:
    source = directory / "source"
    units: dict[str, Path] = {}
    (directory / "units").mkdir()
    for index, (name, providers) in enumerate(files):
        output = directory / "units" / str(index)
        compile_args = [
            "compile",
            "-c",
            str(source / name),
            "--source-root",
            str(source),
            "--package-prefix",
            package,
            "--ir",
            "sac",
            "-o",
            str(output),
        ]
        for provider in providers:
            compile_args += ["-I", str(units[provider])]
        public._cli(*compile_args)
        units[name] = output
    gfir = directory / "gfir"
    public._cli(
        "link",
        *(str(unit) for unit in units.values()),
        "--top",
        top,
        "--target",
        "gfir",
        "-o",
        str(gfir),
    )
    final = directory / "final.ac"
    public._cli("link", "--from-gfir", str(gfir), "--target", "final", "-o", str(final))
    shutil.rmtree(source)
    shutil.rmtree(directory / "units")
    return final


def _rtl_modules(bundle: Path) -> dict[str, tuple[str, str]]:
    receipt = public._receipt(bundle)
    module_names = {}
    for row in receipt["source_groups"]:
        sources = [path for path in row["files"] if path.endswith((".v", ".sv"))]
        if not sources:
            continue
        assert len(sources) == 1
        text = (bundle / sources[0]).read_text(encoding="utf-8")
        name = re.search(r"(?m)^module (\w+)\s*\(", text)
        assert name, sources
        module_names[row["source"]["path"]] = (name.group(1), text)
    return module_names


@pytest.mark.parametrize("unicode_formals", [False, True], ids=["ascii", "unicode"])
def test_source_owned_rtl_groups_and_value_formals_drive_the_same_dual_trace(
    tmp_path: Path,
    unicode_formals: bool,
) -> None:
    source = tmp_path / "source"
    shutil.copytree(preview.FIXTURE / "src", source)
    if unicode_formals:
        counter = source / "counter.py"
        counter.write_text(
            counter.read_text(encoding="utf-8")
            .replace("incoming", "输入")
            .replace("outgoing", "输出"),
            encoding="utf-8",
        )
    final = _link_sources(
        tmp_path,
        [
            ("types.py", ()),
            ("counter.py", ("types.py",)),
            ("design_top.py", ("types.py", "counter.py")),
        ],
        package="preview",
        top="preview.design_top.DesignTop",
    )
    before = final.read_bytes()
    runs = []
    for target in ("cpp", "verilog"):
        binary = execution._bundle(final, tmp_path, target)
        args = ["--cycles", "3"] if target == "cpp" else ["+cycles=3"]
        completed = execution._ok(execution._run([str(binary), *args], timeout=20))
        records = execution._records(completed)
        runs.append(records)
        expected = [100, 200, 100, 200, 0, 0, 0, 0, 3, 10, 3, 10]
        observed = [
            row["values"][0]["value"]
            for row in records
            if row["kind"] == "log" and row["spec"]["event"] == "counter_tick"
        ]
        assert [int(value) for value in observed] == expected
    assert runs[0] == runs[1]
    groups = _rtl_modules(tmp_path / "verilog")
    assert set(groups) == {"counter.py", "design_top.py"}
    child, child_text = groups["counter.py"]
    _, parent_text = groups["design_top.py"]
    assert re.findall(rf"\b{child}\s+(pyc_instance_\w+)\s*\(", parent_text) == [
        "pyc_instance_left",
        "pyc_instance_right",
    ]
    if unicode_formals:
        assert "输入" not in child_text and "输出" not in child_text
        for name in ("输入", "输出"):
            assert "pyc_" + name.encode("utf-8").hex() in child_text
    assert final.read_bytes() == before


def test_distinct_owners_and_similar_authored_formals_stay_distinct(
    tmp_path: Path,
) -> None:
    source = tmp_path / "source"
    for directory in ("left", "right"):
        (source / directory).mkdir(parents=True)
        result = "A" if directory == "left" else "a"
        (source / directory / "child.py").write_text(
            "from typing import Annotated\n"
            "from pycircuit import module\n"
            "@module\n"
            "def Child(A: Annotated[int, range(16)], a: Annotated[int, range(16)]) -> Annotated[int, range(16)]:\n"
            f"    return {result}\n",
            encoding="utf-8",
        )
    (source / "top.py").write_text(
        "from typing import Annotated\n"
        "from pycircuit import log, module, rule, system\n"
        "from checks.left.child import Child as LeftChild\n"
        "from checks.right.child import Child as RightChild\n"
        "@module\n"
        "def Parent(Q0: Annotated[int, range(16)], child_0_outgoing: Annotated[int, range(16)]) -> "
        '{"left_value": Annotated[int, range(16)], "right_value": Annotated[int, range(16)]}:\n'
        "    left = LeftChild(Q0, child_0_outgoing)\n"
        "    right = RightChild(Q0, child_0_outgoing)\n"
        '    return {"left_value": left, "right_value": right}\n'
        "@system\n"
        "def Top():\n"
        "    data: Annotated[int, range(16)] = 3\n"
        "    other: Annotated[int, range(16)] = 10\n"
        "    left_value, right_value = Parent(data, other)\n"
        "    @rule\n"
        "    def tick():\n"
        '        log("info", "left_value", left_value)\n'
        '        log("info", "right_value", right_value)\n',
        encoding="utf-8",
    )
    final = _link_sources(
        tmp_path,
        [
            ("left/child.py", ()),
            ("right/child.py", ()),
            ("top.py", ("left/child.py", "right/child.py")),
        ],
        package="checks",
        top="checks.top.Top",
    )
    for target in ("cpp", "verilog"):
        binary = execution._bundle(final, tmp_path, target)
        args = ["--cycles", "2"] if target == "cpp" else ["+cycles=2"]
        output = execution._ok(execution._run([str(binary), *args], timeout=20))
        rows = execution._records(output)
        for event, value in (("left_value", 3), ("right_value", 10)):
            assert [row[2] for row in execution._observations(rows, "log", event)] == [
                value
            ] * 4
    groups = _rtl_modules(tmp_path / "verilog")
    assert groups["left/child.py"][0] != groups["right/child.py"][0]
