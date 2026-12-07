"""Source literal declarations are resolved before final HWIR."""

from __future__ import annotations

import ast
import shutil
from pathlib import Path

import pytest
import test_public_emit as public
import test_source_preview_workflow as preview
import test_source_system_execution as execution

pytestmark = pytest.mark.system

_PROVIDER = """\
VALUE = 7
ENABLED = True
UNUSED_WIDE = 1208925819614629174706176
"""
_TOP = """\
import pycircuit as ac
from typing import Annotated
from checks.provider import ENABLED, VALUE

@ac.system
def Top():
    number: Annotated[int, range(16)] = VALUE
    @ac.rule
    def tick():
        ac.log("info", "number", number)
        ac.log("info", "enabled", ENABLED)
"""


@pytest.fixture(scope="module")
def final_values(
    tmp_path_factory: pytest.TempPathFactory,
) -> tuple[Path, dict[str, str]]:
    directory = tmp_path_factory.mktemp("final-values-structured")
    source = directory / "source"
    source.mkdir()
    provider = directory / "provider"
    top = directory / "top"
    for name, content, output, inputs in (
        ("provider.py", _PROVIDER, provider, ()),
        ("top.py", _TOP, top, ("-I", str(provider))),
    ):
        file = source / name
        file.write_text(content, encoding="utf-8")
        public._cli(
            "compile",
            "-c",
            str(file),
            "--source-root",
            str(source),
            "--package-prefix",
            "checks",
            "--ir",
            "sac",
            "-o",
            str(output),
            *inputs,
        )

    interface = (provider / "provider.interface.sac").read_text(encoding="utf-8")
    assert all(
        f'name = "{symbol}"' in interface
        for symbol in ("VALUE", "ENABLED", "UNUSED_WIDE")
    )
    source_ops: dict[str, str] = {}
    for line in (provider / "provider.sac").read_text(encoding="utf-8").splitlines():
        if (
            '"ac.constant"' in line
            and 'sym_name = "checks.provider.UNUSED_WIDE"' in line
        ):
            source_ops["unused-wide-constant"] = line
        if '"ac.constant"' in line and 'sym_name = "checks.provider.ENABLED"' in line:
            source_ops["bool-constant"] = line
    assert set(source_ops) == {"unused-wide-constant", "bool-constant"}
    gfir = directory / "gfir"
    public._cli(
        "link",
        str(top),
        str(provider),
        "--top",
        "checks.top.Top",
        "--target",
        "gfir",
        "-o",
        str(gfir),
    )
    for obsolete in (source, provider, top):
        shutil.rmtree(obsolete)
    final = directory / "final.ac"
    public._cli("link", "--from-gfir", str(gfir), "--target", "final", "-o", str(final))
    return final, source_ops


def test_source_values_resolve_identically_after_readback(
    final_values: tuple[Path, dict[str, str]],
    tmp_path: Path,
) -> None:
    final, _ = final_values
    text = final.read_text(encoding="utf-8")
    assert 'path = "provider.py"' in text
    assert '"ac.constant"' not in text and '"ac.type_alias"' not in text
    assert "1208925819614629174706176" not in text
    assert "ac.bits.constant" in text
    traces = []
    for target in ("cpp", "verilog"):
        binary = execution._bundle(final, tmp_path, target)
        args = ["--cycles", "2"] if target == "cpp" else ["+cycles=2"]
        output = execution._ok(execution._run([str(binary), *args], timeout=20))
        rows = execution._records(output)
        for event, value in (("number", 7), ("enabled", 1)):
            assert [row[2] for row in execution._observations(rows, "log", event)] == [
                value,
            ] * 4
        traces.append(rows)
    assert traces[0] == traces[1]


@pytest.mark.parametrize("name", ["unused-wide-constant", "bool-constant"])
def test_valid_source_declarations_are_rejected_if_injected_into_final(
    final_values: tuple[Path, dict[str, str]],
    tmp_path: Path,
    name: str,
) -> None:
    final, declarations = final_values
    original = final.read_text(encoding="utf-8")
    end = original.rindex("}")
    fabricated = tmp_path / f"{name}.ac"
    # A compact SAC envelope omits the occurrence. Supply a valid authored
    # occurrence to isolate the final package boundary from per-op parsing.
    symbol = "UNUSED_WIDE" if name == "unused-wide-constant" else "ENABLED"
    index, site = next(
        (index, node)
        for index, node in enumerate(ast.parse(_PROVIDER).body)
        if isinstance(node, ast.Assign) and node.targets[0].id == symbol
    )
    occurrence = (
        'ac.origin = {expansion = [], site = {ast_path = [{kind = "field", name = "body"}, '
        f'{{kind = "index", value = {index} : i64}}], '
        f"definition = @checks.provider.{symbol}" + "}}, "
    )
    declaration = declarations[name].replace(
        "{ac.declaration_role",
        "{" + occurrence + "ac.declaration_role",
    )
    declaration += f' loc("provider.py":{site.lineno}:{site.col_offset + 1})'
    fabricated.write_text(
        original[:end] + declaration + "\n" + original[end:], encoding="utf-8"
    )
    checked = execution._run(
        [
            str(public._native() / "bin/pycircuit-link"),
            "--design",
            str(fabricated),
            "--verify-only",
            "--require-final",
        ]
    )
    assert checked.returncode == 1
    diagnostic = "operation outside closed executable hardware package"
    assert diagnostic in checked.stderr
    for target in ("cpp", "verilog"):
        output, fresh = tmp_path / target, tmp_path / f"{target}-fresh"
        public._emit(final, target, output)
        snapshot = preview._tree_bytes(output)
        for destination, replace in ((fresh, False), (output, True)):
            error = public._emit(
                fabricated, target, destination, replace=replace, expected=1
            )
            assert not error.stdout and diagnostic in error.stderr
        assert not fresh.exists()
        assert preview._tree_bytes(output) == snapshot
