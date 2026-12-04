"""Verify Source ACIR namespace bindings across provider, facade and consumer units."""

from __future__ import annotations

import os
import re
from pathlib import Path

import pytest
from test_source_system_execution import _ok, _run
from test_source_unit_packet import _compile_unit

pytestmark = pytest.mark.system

PROVIDER = """\
import pycircuit as ac

LIMIT = 7
ALSO_LIMIT = 7
ENABLED = True

@ac.struct
class Payload:
    value: ac.u8 = 7

@ac.struct
class Unused:
    value: bool

@ac.struct
class _Private:
    value: bool

def Make() -> Payload:
    return Payload()

@ac.module
def Pass(source: ac.u8) -> ac.u8:
    return source
"""


def _compile(root: Path, output: Path, stem: str, text: str, headers=()):
    output.mkdir()
    source = root / (stem + ".py")
    source.write_text(text, encoding="utf-8")
    return _compile_unit(source, source_root=root, output_root=output, headers=headers)


def _compile_ok(root: Path, output: Path, stem: str, text: str, headers=()):
    unit = _compile(root, output, stem, text, headers)
    assert unit.completed.returncode == 0, unit.completed.stderr
    assert unit.body.is_file() and unit.interface.is_file()
    return unit


def _namespace(path: Path) -> tuple[dict[str, str], list[tuple[str, str]]]:
    attrs = path.read_text(encoding="utf-8").splitlines()[0]
    exports = attrs.split("ac.source.exports = ", 1)[1].split(
        ", ac.source.import_bindings = ", 1
    )[0]
    imports = attrs.split("ac.source.import_bindings = ", 1)[1].split(
        ", ac.source.imports = ", 1
    )[0]
    imported = re.findall(
        r'name = "([^"]+)", site = .*?, source = \{[^}]+\}, target = @([^}, ]+)',
        imports,
    )
    bindings = dict(
        re.findall(r'name = "([^"]+)", site = .*?target = @([^}, ]+)', exports)
    )
    for index, name in re.findall(
        r'import_binding = (\d+) : i64, (?:module, )?name = "([^"]+)"', exports
    ):
        assert name not in bindings
        bindings[name] = imported[int(index)][1]
    return bindings, imported


@pytest.fixture
def provider(tmp_path: Path):
    root = tmp_path / "source"
    root.mkdir()
    unit = _compile_ok(root, tmp_path / "provider", "provider", PROVIDER)
    return root, unit


def test_aliases_private_and_unused_imports_have_exact_namespace_mapping(
    tmp_path: Path, provider
) -> None:
    root, unit = provider
    facade = _compile_ok(
        root,
        tmp_path / "facade",
        "facade",
        """\
import pycircuit as ac
from demo.provider import (Payload as Item, LIMIT, ALSO_LIMIT as Same,
                           ENABLED as Switch, Make, Unused as NeverUsed,
                           _Private as _Hidden)
LOCAL = 7

def Read() -> ac.u8:
    return Make().value
""",
        (unit.interface,),
    )
    exports, imports = _namespace(facade.interface)
    assert exports == {
        "Item": "demo.provider.Payload",
        "LIMIT": "demo.provider.LIMIT",
        "LOCAL": "demo.facade.LOCAL",
        "Make": "demo.provider.Make",
        "NeverUsed": "demo.provider.Unused",
        "Read": "demo.facade.Read",
        "Same": "demo.provider.ALSO_LIMIT",
        "Switch": "demo.provider.ENABLED",
        "_Hidden": "demo.provider._Private",
    }
    assert dict(imports) == {
        name: "demo.provider." + name
        for name in (
            "ALSO_LIMIT",
            "ENABLED",
            "LIMIT",
            "Make",
            "Payload",
            "Unused",
            "_Private",
        )
    }
    assert _namespace(facade.body) == (exports, imports)
    assert "func.func private @demo.provider.Make" in facade.body.read_text()


def test_chained_facade_uses_only_headers_and_the_actual_pure_helper(
    tmp_path: Path, provider
) -> None:
    root, unit = provider
    facade = _compile_ok(
        root,
        tmp_path / "facade",
        "facade",
        """from demo.provider import (
    Payload as Item, LIMIT as Bound, ALSO_LIMIT as Mirror, ENABLED, Make
)
""",
        (unit.interface,),
    )
    (root / "provider.py").unlink()
    (root / "facade.py").unlink()
    provider_body, facade_body = unit.body.read_bytes(), facade.body.read_bytes()
    unit.body.unlink()
    facade.body.unlink()
    consumer = """\
import pycircuit as ac
from demo.facade import Item, Bound as Limit, Mirror as Same, ENABLED as Active, Make

def Read() -> ac.u8:
    return Make().value

@ac.module
def Top() -> ac.u8:
    return Read()
"""
    first = _compile_ok(
        root,
        tmp_path / "first",
        "consumer",
        consumer,
        (unit.interface, facade.interface),
    )
    second = _compile_ok(
        root,
        tmp_path / "second",
        "consumer",
        consumer,
        (facade.interface, unit.interface),
    )
    assert first.body.read_bytes() == second.body.read_bytes()
    assert first.interface.read_bytes() == second.interface.read_bytes()
    body = first.body.read_text(encoding="utf-8")
    assert "call @demo.provider.Make()" in body
    assert "ac.struct.get" in body
    exports, imports = _namespace(first.interface)
    assert exports["Item"] == "demo.provider.Payload"
    assert exports["Make"] == "demo.provider.Make"
    assert exports["Active"] == "demo.provider.ENABLED"
    assert exports["Limit"] == "demo.provider.LIMIT"
    assert exports["Same"] == "demo.provider.ALSO_LIMIT"
    assert dict(imports)["Bound"] == exports["Limit"]
    assert dict(imports)["Mirror"] == exports["Same"]
    assert dict(imports)["ENABLED"] == exports["Active"]

    unit.body.write_bytes(provider_body)
    facade.body.write_bytes(facade_body)
    package = tmp_path / "package"
    arguments = [os.environ["PYCIRCUIT_LINKER"]]
    for source in (unit, facade, first):
        arguments.extend(
            ("--body", str(source.body), "--header", str(source.interface))
        )
    _ok(_run(arguments + ["--top", "demo.consumer.Top", "--output", str(package)]))
    final = tmp_path / "verified.ac"
    _ok(
        _run(
            [
                os.environ["PYCIRCUIT_OPT"],
                str(package / "design.gfir.mlir"),
                "--gfir-to-hwir",
                "--ac-verify-hardware",
                "-o",
                str(final),
            ]
        )
    )
    assert "#ac.math_int<7>" in final.read_text(encoding="utf-8")


def test_multiple_aliases_preserve_both_import_sites(tmp_path: Path, provider) -> None:
    root, unit = provider
    aliases = _compile_ok(
        root,
        tmp_path / "aliases",
        "aliases",
        """from demo.provider import Payload as A, Payload as B
import pycircuit as ac

@ac.struct
class Thing:
    value: bool
""",
        (unit.interface,),
    )
    exports, imports = _namespace(aliases.interface)
    assert exports == {
        "A": "demo.provider.Payload",
        "B": "demo.provider.Payload",
        "Thing": "demo.aliases.Thing",
    }
    assert imports == [("Payload", "demo.provider.Payload")] * 2


def test_owned_private_helper_cannot_be_reexported(tmp_path: Path, provider) -> None:
    root, unit = provider
    text = "from demo.provider import Make\n"
    _compile_ok(root, tmp_path / "accepted", "facade", text, (unit.interface,))
    header = unit.interface.read_text(encoding="utf-8")
    original = "func.func @demo.provider.Make("
    assert header.count(original) == 1
    unit.interface.write_text(
        header.replace(original, "func.func private @demo.provider.Make("),
        encoding="utf-8",
    )
    rejected = _compile(root, tmp_path / "rejected", "facade", text, (unit.interface,))
    assert rejected.completed.returncode == 1
    assert "private lexical helpers cannot be namespace exports" in (
        rejected.completed.stderr
    )
    assert not rejected.body.exists() and not rejected.interface.exists()


@pytest.mark.parametrize(
    ("text", "diagnostic"),
    (
        (
            """\
import pycircuit as ac
from demo.provider import Missing

@ac.struct
class Missing:
    value: bool
""",
            "is absent from explicit headers",
        ),
        (
            """\
from demo.provider import Payload as T

def Choose() -> T:
    return T(value=7)

from demo.provider import Unused as T
""",
            "duplicate",
        ),
    ),
    ids=("invalid-import-before-shadow", "different-nominal-rebind"),
)
def test_namespace_failure_cannot_publish_a_retargeted_definition(
    tmp_path: Path, provider, text: str, diagnostic: str
) -> None:
    root, unit = provider
    invalid = _compile(root, tmp_path / "invalid", "invalid", text, (unit.interface,))
    assert invalid.completed.returncode == 1, invalid.completed.stderr
    assert diagnostic in invalid.completed.stderr.lower()
    assert not invalid.body.exists() and not invalid.interface.exists()


def test_module_facade_preserves_canonical_child_definition(
    tmp_path: Path, provider
) -> None:
    root, unit = provider
    facade = _compile_ok(
        root,
        tmp_path / "facade",
        "facade",
        "from demo.provider import Pass as Channel\n",
        (unit.interface,),
    )
    (root / "provider.py").unlink()
    (root / "facade.py").unlink()
    unit.body.unlink()
    facade.body.unlink()
    consumer = _compile_ok(
        root,
        tmp_path / "consumer",
        "consumer",
        """\
import pycircuit as ac
from demo.facade import Channel

@ac.module
def Root(a: ac.u8, b: ac.u8) -> tuple[ac.u8, ac.u8]:
    left = Channel(a)
    right = Channel(b)
    return left, right
""",
        (unit.interface, facade.interface),
    )
    assert _namespace(facade.interface)[0]["Channel"] == "demo.provider.Pass"
    assert dict(_namespace(consumer.interface)[1])["Channel"] == "demo.provider.Pass"
    text = consumer.body.read_text(encoding="utf-8")
    operations = [line for line in text.splitlines() if "ac.source.instance" in line]
    assert len(operations) == 2
    assert all("@demo.provider.Pass" in line for line in operations)
    assert any("@left" in line for line in operations)
    assert any("@right" in line for line in operations)
