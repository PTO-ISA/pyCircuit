"""Both readers of a native C++ bundle accept split-file and single-pair groups."""

from __future__ import annotations

import json
import shlex
import subprocess
import sys
from pathlib import Path

import pytest
from pycircuit._driver import _DriverError
from pycircuit._emit import _target_files

pytestmark = pytest.mark.unit

ROOT = Path(__file__).resolve().parents[2]
UNPACK = ROOT / "tests/compiler/lit/CodeGen/Inputs/unpack_bundle.py"
OWNER = {
    "package": "example_hello_counter",
    "path": "hello_counter/hello_counter.py",
}
ENTRY = {
    "definition": '@"example_hello_counter.hello_counter.HelloCounter"',
    "arguments": [],
}
HEADER = "sources/example_hello_counter/hello_counter/HelloCounter.hpp"
SOURCE = "sources/example_hello_counter/hello_counter/HelloCounter.cpp"


def _file(path, kind):
    return {
        "path": path,
        "kind": kind,
        "definitions": ["HelloCounter"],
        "text": f"// {path}\n",
    }


def _payload(groups, **members):
    return {
        "entry": ENTRY,
        "entry_source": OWNER,
        "reset_semantics": "strict",
        "needs_four_state": False,
        "system_samples": [],
        "source_check_count": 0,
        "support_header": "// support\n",
        "system_header": "// system header\n",
        "simulation_main": "int main(int, char**);\n",
        "simulation_config": "{}\n",
        "source_groups": groups,
        "source_maps": [],
        **members,
    }


def _split_groups():
    return [
        {"source": OWNER, "files": [_file(HEADER, "header"), _file(SOURCE, "source")]}
    ]


def _single_pair_group():
    return {
        "source": OWNER,
        "header_path": "sources/demo/root.hpp",
        "header": "// root header\n",
        "source_path": "sources/demo/root.cpp",
        "implementation": "// root source\n",
    }


def _split_payload():
    return _payload(
        _split_groups(),
        support_path="model_support.hpp",
        system_header_path="system.hpp",
        system_source_path="system.cpp",
        system_source="// system source\n",
    )


def _unpack(payload, tmp_path):
    # The lit helper is a standalone script, so it runs the way lit runs it.
    bundle = tmp_path / "bundle.json"
    out = tmp_path / "out"
    bundle.write_text(json.dumps(payload), encoding="utf-8")
    subprocess.run([sys.executable, UNPACK, bundle, out], check=True)
    written = sorted(
        path.relative_to(out).as_posix() for path in out.rglob("*") if path.is_file()
    )
    listed = [
        Path(shlex.split(line)[0]).resolve()
        for line in (out / "sources.rsp").read_text(encoding="utf-8").splitlines()
        if line
    ]
    return out, written, listed


def _library_sources(cmake):
    # The declaration line is followed by one quoted path per library source.
    marker = "add_library(pycircuit_modules STATIC"
    start = cmake.index(marker)
    return [
        line.strip().strip('"')
        for line in cmake[start : cmake.index("\n )", start)].splitlines()[1:]
    ]


def test_split_files_form_one_library_with_the_system_source():
    files, receipt = _target_files(_split_payload(), "cpp")
    assert files[HEADER] == (f"// {HEADER}\n", "header")
    assert files[SOURCE] == (f"// {SOURCE}\n", "source")
    assert files["model_support.hpp"] == ("// support\n", "runtime-glue")
    assert files["system.hpp"] == ("// system header\n", "runtime-glue")
    assert files["system.cpp"] == ("// system source\n", "runtime-glue")
    # The simulation main calls the entry that only the system source defines.
    assert _library_sources(files["CMakeLists.txt"][0]) == [SOURCE, "system.cpp"]
    assert (
        "add_executable(pycircuit_sim simulation_main.cpp)"
        in files["CMakeLists.txt"][0]
    )
    assert receipt["source_groups"] == [{"source": OWNER, "files": [SOURCE, HEADER]}]


def test_single_pair_groups_keep_the_default_support_names():
    files, receipt = _target_files(_payload([_single_pair_group()]), "cpp")
    assert files["pycircuit_support.hpp"] == ("// support\n", "runtime-glue")
    assert files["pycircuit_system.hpp"] == ("// system header\n", "runtime-glue")
    assert files["sources/demo/root.hpp"] == ("// root header\n", "header")
    assert files["sources/demo/root.cpp"] == ("// root source\n", "source")
    assert _library_sources(files["CMakeLists.txt"][0]) == ["sources/demo/root.cpp"]
    assert receipt["source_groups"] == [
        {"source": OWNER, "files": ["sources/demo/root.cpp", "sources/demo/root.hpp"]}
    ]


def test_unpack_writes_the_split_tree_and_lists_every_library_source(tmp_path):
    out, written, listed = _unpack(_split_payload(), tmp_path)
    assert written == [
        "config.json",
        "model_support.hpp",
        "simulation_main.cpp",
        "sources.rsp",
        SOURCE,
        HEADER,
        "system.cpp",
        "system.hpp",
    ]
    # One absolute path per library source; the driver stays out of the list.
    assert listed == [(out / SOURCE).resolve(), (out / "system.cpp").resolve()]
    assert all(path.is_file() for path in listed)
    assert (out / HEADER).read_text(encoding="utf-8") == f"// {HEADER}\n"


def test_unpack_keeps_the_single_pair_layout(tmp_path):
    out, written, listed = _unpack(_payload([_single_pair_group()]), tmp_path)
    assert written == [
        "config.json",
        "pycircuit_support.hpp",
        "pycircuit_system.hpp",
        "simulation_main.cpp",
        "sources.rsp",
        "sources/demo/root.cpp",
        "sources/demo/root.hpp",
    ]
    assert listed == [(out / "sources/demo/root.cpp").resolve()]


def test_header_only_group_adds_no_library_source():
    legacy = {
        "source": OWNER,
        "header_path": "sources/demo/root.hpp",
        "header": "// root header\n",
        "source_path": None,
        "implementation": None,
    }
    files, _ = _target_files(_payload([legacy]), "cpp")
    assert _library_sources(files["CMakeLists.txt"][0]) == []
    assert "sources/demo/root.cpp" not in files


@pytest.mark.parametrize("kind", ["script", "Header", ""])
def test_unknown_file_kind_is_rejected(kind):
    with pytest.raises(_DriverError, match="invalid file kind"):
        _target_files(
            _payload([{"source": OWNER, "files": [_file(SOURCE, kind)]}]), "cpp"
        )


LEAF = "sources/example_tree/tree/Leaf.cpp"
MIDDLE = "sources/example_tree/middle/Middle.cpp"
ROOT = "sources/example_tree/tree/Root.cpp"
OTHER_OWNER = {"package": "example_tree", "path": "middle/middle.py"}


def _crossed_payload(order):
    # The leaf and the root come from one Python file and the layer between
    # them from another, so the groups alone cannot state the order the
    # definitions were registered in.
    return _payload(
        [
            {"source": OWNER, "files": [_file(LEAF, "source"), _file(ROOT, "source")]},
            {"source": OTHER_OWNER, "files": [_file(MIDDLE, "source")]},
        ],
        support_path="model_support.hpp",
        system_header_path="system.hpp",
        system_source_path="system.cpp",
        system_source="// system source\n",
        **({"compile_order": order} if order is not None else {}),
    )


def test_compile_order_decides_the_library_order_in_both_readers(tmp_path):
    order = [LEAF, MIDDLE, ROOT, "system.cpp"]
    files, _ = _target_files(_crossed_payload(order), "cpp")
    assert _library_sources(files["CMakeLists.txt"][0]) == order
    out, _, listed = _unpack(_crossed_payload(order), tmp_path)
    assert listed == [(out / path).resolve() for path in order]


def test_without_compile_order_the_groups_decide():
    files, _ = _target_files(_crossed_payload(None), "cpp")
    assert _library_sources(files["CMakeLists.txt"][0]) == [
        LEAF,
        ROOT,
        MIDDLE,
        "system.cpp",
    ]


@pytest.mark.parametrize(
    "order",
    [
        [LEAF, MIDDLE, ROOT],
        [LEAF, LEAF, MIDDLE, ROOT, "system.cpp"],
        [LEAF, MIDDLE, ROOT, "system.cpp", "model_support.hpp"],
    ],
)
def test_a_compile_order_that_is_not_the_sources_once_each_is_rejected(order, tmp_path):
    with pytest.raises(_DriverError, match="invalid compile order"):
        _target_files(_crossed_payload(order), "cpp")
    with pytest.raises(subprocess.CalledProcessError):
        _unpack(_crossed_payload(order), tmp_path)
