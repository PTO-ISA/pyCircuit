"""Checks for the existing Source ACIR interface and Structured field dependency plan."""

import json
import re
from pathlib import Path


def module_header(header, symbol):
    return next(
        line for line in header.splitlines()
        if line.lstrip().startswith(f"ac.source.module.import @{symbol}(")
    )


def parameter_kinds(header, symbol):
    row = module_header(header, symbol)
    types = row.split("(", 1)[1].split(") ->", 1)[0].split(", ")
    names = re.search(r"input_names = (\[[^\]]*\])", row).group(1)
    kinds = {}
    for name, ty in zip(json.loads(names), types, strict=True):
        if ty.startswith("!ac.bits<"):
            kinds[name] = '"fixed_bits"'
        else:
            assert ty.startswith(("!ac.struct<", "!ac.enum<")), (name, ty)
            kinds[name] = '"nominal"'
    return kinds


def field_dependencies(cli, run, checker, units, top, graph):
    cli("link", *units, "--top", top, "--target", "gfir", "-o", graph)
    receipt = json.loads((graph / "gfir.json").read_text())
    plan = json.loads(run([checker, graph / receipt["design"]["path"]]).stdout)
    assert not plan["explicit_domains"], plan
    dependencies = {}
    for row in plan["outputs"]:
        assert len(row["path"]) <= 1, row
        name = row["path"][0] if row["path"] else row["name"]
        assert name not in dependencies, row
        dependencies[name] = set(row["inputs"])
    return dependencies


def verify_packed_width_limit(cli, unit, top, graph, absent, prior):
    """A bounded source graph can exceed the shared physical layout capacity."""
    cli("link", unit, "--top", top, "--target", "gfir", "-o", graph)
    before = {p.name: p.read_bytes() for p in graph.iterdir()}
    arguments = ("link", "--from-gfir", graph, "--target", "final", "-o")
    rejected = cli(*arguments, absent, code=1)
    assert "unsupported packed leaf" in rejected.stderr, rejected.stderr
    assert not absent.exists(), absent
    cli(*arguments, prior, "--replace", code=1)
    assert {p.name: p.read_bytes() for p in graph.iterdir()} == before
    return rejected.stderr


def forge_fixed_input_kind(path, symbol):
    """Change only the source kind in a valid same-width Source ACIR interface."""
    header = path.read_text()
    row = module_header(header, symbol)
    assert "argument_kinds =" not in row and "input_names = [\"value\"]" in row
    forged = row.replace(
        'input_names = ["value"]',
        'argument_kinds = {value = "integer"}, input_names = ["value"]',
        1,
    )
    path.write_text(header.replace(row, forged, 1))


def runtime_archive(source_compiler):
    root = Path(source_compiler).resolve().parent.parent
    libraries = (root / "runtime/libpyc6_runtime.a", *sorted(root.glob("lib*/libpyc6_runtime.a")))
    resolved = next((path for path in libraries if path.is_file()), None)
    assert resolved is not None, f"Runtime archive missing from {root}"
    return resolved
