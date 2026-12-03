"""Source-owned C++ groups survive final-program serialization and link.

The source units in this test are captured and linked through the current
private source bridges. The C++ source-parts bridge receives only the saved
final artifact in a fresh process, so passing this test requires the final
program to retain the source ownership needed by backend emission.
"""

from __future__ import annotations

import json
import os
import re
import shutil
import subprocess
from dataclasses import dataclass
from pathlib import Path

import pytest
import test_public_emit as public
import test_source_preview_workflow as preview
from pycircuit._source_capture import _capture_source_file
from pycircuit._source_transport import _emit_source_transport

pytestmark = pytest.mark.system

ROOT = Path(__file__).resolve().parents[2]
GFSIM_INCLUDE = ROOT / "include"

TYPES = """\
from typing import Annotated

Word = Annotated[int, range(256)]
Phase = Annotated[int, range(8)]
"""

# The child owns one hidden register per instance and writes to a register
# borrowed from its parent. The two instances keep distinct copies of that
# state without duplicating either parent output.
COUNTER_CHILD = """\
from pycircuit import module, rule
from .types import Word

@module
def Counter(incoming: Word, outgoing: Word):
    count: Word = 0

    @rule
    def capture():
        nonlocal count
        count = incoming

    @rule
    def forward():
        nonlocal outgoing
        outgoing = count

    capture()
    forward()
"""

COUNTER_SYSTEM = """\
from pycircuit import system, rule, log, report
from .types import Word, Phase
from .counter import Counter

@system
def TestCounters():
    left_input: Word = 3
    right_input: Word = 10
    left_output: Word = 100
    right_output: Word = 200
    phase: Phase = 0
    left = Counter(left_input, left_output)
    right = Counter(right_input, right_output)

    @rule
    def fixture():
        nonlocal phase
        if phase == 0:
            assert left_output == 100 and right_output == 200, "reset values"
        elif phase == 1:
            assert left_output == 0 and right_output == 0, "first commit"
            log("info", "left", left_output)
            log("info", "right", right_output)
        elif phase == 2:
            assert left_output == 3 and right_output == 10, "second commit"
            log("info", "left", left_output)
            log("info", "right", right_output)
            report("completed", 1)
        if phase < 3:
            phase = phase + 1

    fixture()
"""


@dataclass(frozen=True)
class SourceUnit:
    source: Path
    body: Path
    header: Path


def _tool(env_name: str, name: str) -> str:
    configured = os.environ.get(env_name)
    if configured:
        return configured
    found = shutil.which(name)
    if not found:
        raise AssertionError(f"set {env_name} or put {name} on PATH")
    return found


def _source_unit_harness() -> str:
    return _tool("PYCIRCUIT_SOURCE_COMPILER", "pycircuit-source-unit")


def _design_harness() -> str:
    return _tool("PYCIRCUIT_LINKER", "pycircuit-link")


def _source_parts_harness() -> str:
    return _tool("PYCIRCUIT_EMITTER", "pycircuit-emit")


def _compile_source(
    source: Path,
    *,
    source_root: Path,
    output_dir: Path,
    headers: tuple[Path, ...] = (),
    package: str = "demo",
) -> SourceUnit:
    output_dir.mkdir(parents=True, exist_ok=True)
    capture = _capture_source_file(source, source_root=source_root)
    transport = output_dir / f"{source.stem}.transport.mlir"
    body = output_dir / f"{source.stem}.body.mlir"
    header = output_dir / f"{source.stem}.interface.mlir"
    transport.write_text(_emit_source_transport(capture), encoding="utf-8")
    command = [
        _source_unit_harness(),
        "--capture",
        str(transport),
        "--package",
        package,
        "--path",
        source.relative_to(source_root).as_posix(),
    ]
    for dependency in headers:
        command.extend(("--header", str(dependency)))
    command.extend(("--body-out", str(body), "--interface-out", str(header)))
    completed = subprocess.run(command, text=True, capture_output=True, check=False)
    assert completed.returncode == 0, completed.stderr
    assert body.is_file() and header.is_file()
    return SourceUnit(source, body, header)


def _link(
    units: list[SourceUnit],
    output: Path,
    *,
    top: str = "demo.test_counters.TestCounters",
    role: str | None = "testbench",
) -> subprocess.CompletedProcess[str]:
    command = [_design_harness()]
    for unit in units:
        command.extend(("--body", str(unit.body), "--header", str(unit.header)))
    command.extend(("--top", top, "--target", "final", "--output", str(output)))
    if role:
        command.extend(("--role", role))
    return subprocess.run(command, text=True, capture_output=True, check=False)


def _build_final(tmp_path: Path, *, reverse_units: bool = False) -> Path:
    source_root = tmp_path / "source"
    source_root.mkdir(parents=True)
    (source_root / "types.py").write_text(TYPES, encoding="utf-8")
    (source_root / "counter.py").write_text(COUNTER_CHILD, encoding="utf-8")
    (source_root / "test_counters.py").write_text(COUNTER_SYSTEM, encoding="utf-8")

    types = _compile_source(
        source_root / "types.py",
        source_root=source_root,
        output_dir=tmp_path / "units/types",
    )
    counter = _compile_source(
        source_root / "counter.py",
        source_root=source_root,
        output_dir=tmp_path / "units/counter",
        headers=(types.header,),
    )
    system = _compile_source(
        source_root / "test_counters.py",
        source_root=source_root,
        output_dir=tmp_path / "units/test_counters",
        headers=(types.header, counter.header),
    )
    final = tmp_path / "test_counters.final.ac"
    units = [types, counter, system]
    linked = _link(list(reversed(units)) if reverse_units else units, final)
    assert linked.returncode == 0, linked.stderr
    assert final.is_file()
    return final


def _build_static_profile_final(tmp_path: Path) -> Path:
    source_root = tmp_path / "static-source"
    source_root.mkdir(parents=True)
    (source_root / "types.py").write_text(TYPES, encoding="utf-8")
    source = source_root / "static_root.py"
    source.write_text(
        "from pycircuit import module\n"
        "from .types import Word\n\n"
        "@module\n"
        "def StaticRoot():\n"
        "    value: Word = 0\n",
        encoding="utf-8",
    )
    types = _compile_source(
        source_root / "types.py",
        source_root=source_root,
        output_dir=tmp_path / "static-units/types",
    )
    unit = _compile_source(
        source,
        source_root=source_root,
        output_dir=tmp_path / "static-units/static_root",
        headers=(types.header,),
    )
    final = tmp_path / "static_root.final.ac"
    linked = _link([types, unit], final, top="demo.static_root.StaticRoot", role=None)
    assert linked.returncode == 0, linked.stderr
    return final


def _emit_parts(final: Path) -> subprocess.CompletedProcess[str]:
    return subprocess.run(
        [_source_parts_harness(), str(final)],
        text=True,
        capture_output=True,
        check=False,
    )


def _emit_legacy(
    final: Path, target: str, output: Path
) -> subprocess.CompletedProcess[str]:
    return subprocess.run(
        [
            _design_harness(),
            "--design",
            str(final),
            "--target",
            target,
            "--role",
            "testbench",
            "--output",
            str(output),
        ],
        text=True,
        capture_output=True,
        check=False,
    )


def _write_parts(tmp_path: Path, payload: dict) -> tuple[Path, list[dict]]:
    output = tmp_path / "cpp-parts"
    output.mkdir()
    (output / "pycircuit_support.hpp").write_text(
        payload["support_header"], encoding="utf-8"
    )
    (output / "pycircuit_system.hpp").write_text(
        payload["system_header"], encoding="utf-8"
    )

    groups = payload["source_groups"]
    for group in groups:
        for key in ("header_path", "source_path"):
            if group[key] is None:
                assert key == "source_path" and group["implementation"] is None
                continue
            relative = Path(group[key])
            assert not relative.is_absolute() and ".." not in relative.parts
        header_path = output / group["header_path"]
        header_path.parent.mkdir(parents=True, exist_ok=True)
        header_path.write_text(group["header"], encoding="utf-8")
        if group["source_path"] is not None:
            source_path = output / group["source_path"]
            source_path.parent.mkdir(parents=True, exist_ok=True)
            source_path.write_text(group["implementation"], encoding="utf-8")
    return output, groups


def _cxx() -> str:
    return _tool("CXX", "clang++")


def _include_args(output: Path) -> list[str]:
    return ["-I", str(output), "-I", str(GFSIM_INCLUDE)]


def _compile_groups(output: Path, groups: list[dict], tmp_path: Path) -> list[Path]:
    cxx = _cxx()
    include_args = _include_args(output)
    headers = [output / "pycircuit_support.hpp", output / "pycircuit_system.hpp"]
    headers += [output / group["header_path"] for group in groups]
    for header in headers:
        checked = subprocess.run(
            [
                cxx,
                "-std=c++20",
                *include_args,
                "-x",
                "c++",
                "-fsyntax-only",
                str(header),
            ],
            text=True,
            capture_output=True,
            check=False,
        )
        assert checked.returncode == 0, f"{header}:\n{checked.stderr}"

    objects: list[Path] = []
    for index, group in enumerate(groups):
        if group["source_path"] is None:
            assert group["implementation"] is None
            continue
        source = output / group["source_path"]
        object_file = tmp_path / f"source-group-{index}.o"
        compiled = subprocess.run(
            [
                cxx,
                "-std=c++20",
                *include_args,
                "-c",
                str(source),
                "-o",
                str(object_file),
            ],
            text=True,
            capture_output=True,
            check=False,
        )
        assert compiled.returncode == 0, f"{source}:\n{compiled.stderr}"
        objects.append(object_file)
    return objects


DRIVER = """\
#include "pycircuit_system.hpp"
#include <iostream>

int second_consumer();

static int run_once(FinalSystem &model, const char *tag) {
  model.Reset();
  for (int i = 0; i < 5; ++i) {
    const auto step = model.Step();
    for (const auto &event : model.Observations().Events())
      std::cout << tag << " EV " << event.value.bits << "\\n";
    if (step == gfsim::SimStepResult::Failed ||
        step == gfsim::SimStepResult::InvalidState) return 5;
    if (step == gfsim::SimStepResult::Quiescent) break;
  }
  return 0;
}

int main() {
  FinalSystem model;
  model.Build();
  if (int first = run_once(model, "A")) return first;
  if (int second = run_once(model, "B")) return second;
  if (second_consumer() != 0) return 9;
  std::cout << "DONE\\n";
  return 0;
}
"""


def _run_cpp(tmp_path: Path, output: Path, objects: list[Path]) -> str:
    driver = tmp_path / "source_parts_driver.cpp"
    driver.write_text(DRIVER, encoding="utf-8")
    consumer = tmp_path / "source_parts_second_consumer.cpp"
    consumer.write_text(
        """\
#include "pycircuit_system.hpp"

int second_consumer() {
  FinalSystem model;
  model.Build();
  model.Reset();
  return model.cycle() == 0 ? 0 : 1;
}
""",
        encoding="utf-8",
    )
    consumer_object = tmp_path / "source-parts-second-consumer.o"
    consumer_compiled = subprocess.run(
        [
            _cxx(),
            "-std=c++20",
            *_include_args(output),
            "-c",
            str(consumer),
            "-o",
            str(consumer_object),
        ],
        text=True,
        capture_output=True,
        check=False,
    )
    assert consumer_compiled.returncode == 0, consumer_compiled.stderr
    binary = tmp_path / "source_parts_cpp"
    compiled = subprocess.run(
        [
            _cxx(),
            "-std=c++20",
            *_include_args(output),
            str(driver),
            *(str(obj) for obj in objects),
            str(consumer_object),
            "-o",
            str(binary),
        ],
        text=True,
        capture_output=True,
        check=False,
    )
    assert compiled.returncode == 0, compiled.stderr
    ran = subprocess.run([str(binary)], text=True, capture_output=True, check=False)
    assert (
        ran.returncode == 0
    ), f"cpp run rc={ran.returncode}\n{ran.stdout}\n{ran.stderr}"
    return ran.stdout


def _run_legacy_cpp(tmp_path: Path, model: Path) -> str:
    driver = tmp_path / "legacy_source_parts_driver.cpp"
    driver.write_text(
        """\
#include "gfsim/SimSystem.h"
#include "legacy_model.hpp"
#include <iostream>

static int run_once(FinalSystem &model, const char *tag) {
  model.Reset();
  for (int i = 0; i < 5; ++i) {
    const auto step = model.Step();
    for (const auto &event : model.Observations().Events())
      std::cout << tag << " EV " << event.value.bits << "\\n";
    if (step == gfsim::SimStepResult::Failed ||
        step == gfsim::SimStepResult::InvalidState) return 5;
    if (step == gfsim::SimStepResult::Quiescent) break;
  }
  return 0;
}

int main() {
  FinalSystem model;
  model.Build();
  if (int first = run_once(model, "A")) return first;
  if (int second = run_once(model, "B")) return second;
  return 0;
}
""",
        encoding="utf-8",
    )
    shutil.copy2(model, tmp_path / "legacy_model.hpp")
    binary = tmp_path / "legacy_source_parts_cpp"
    compiled = subprocess.run(
        [
            _cxx(),
            "-std=c++20",
            "-I",
            str(GFSIM_INCLUDE),
            str(driver),
            "-o",
            str(binary),
        ],
        text=True,
        capture_output=True,
        check=False,
    )
    assert compiled.returncode == 0, compiled.stderr
    ran = subprocess.run([str(binary)], text=True, capture_output=True, check=False)
    assert (
        ran.returncode == 0
    ), f"legacy cpp rc={ran.returncode}\n{ran.stdout}\n{ran.stderr}"
    return ran.stdout


def _run_legacy_verilog(tmp_path: Path, model: Path) -> str:
    testbench = tmp_path / "source_parts_tb.sv"
    testbench.write_text(
        """\
module tb;
  logic clk = 1'b0;
  logic reset = 1'b1;
  FinalModelSim dut(.clk(clk), .reset(reset));
  task automatic tick;
    begin #1 clk = 1'b1; #1 clk = 1'b0; #1; end
  endtask
  initial begin
    tick();
    reset = 1'b0;
    repeat (5) tick();
    reset = 1'b1;
    tick();
    reset = 1'b0;
    repeat (5) tick();
    $finish;
  end
endmodule
""",
        encoding="utf-8",
    )
    binary = tmp_path / "source_parts.vvp"
    compiled = subprocess.run(
        [
            _tool("IVERILOG", "iverilog"),
            "-g2012",
            "-s",
            "tb",
            "-o",
            str(binary),
            str(model),
            str(testbench),
        ],
        text=True,
        capture_output=True,
        check=False,
    )
    assert compiled.returncode == 0, compiled.stderr
    ran = subprocess.run(
        [_tool("VVP", "vvp"), str(binary)],
        text=True,
        capture_output=True,
        check=False,
    )
    assert ran.returncode == 0, ran.stderr
    return ran.stdout


def _rtl_trace(stdout: str) -> list[int]:
    values = []
    for line in stdout.splitlines():
        fields = line.split()
        if len(fields) == 8 and fields[0] == "AC_OBS":
            values.append(int(fields[5]))
    return values


def _trace(stdout: str, tag: str) -> list[int]:
    return [
        int(match.group(1))
        for match in re.finditer(rf"^{tag} EV (\d+)$", stdout, re.MULTILINE)
    ]


@pytest.fixture(scope="module")
def saved_design(tmp_path_factory: pytest.TempPathFactory) -> tuple[Path, Path]:
    root = tmp_path_factory.mktemp("structured-source-parts")
    source = root / "source"
    shutil.copytree(preview.FIXTURE / "src", source)
    units = {}
    for name, imports in (("types", ()), ("counter", ("types",)), ("design_top", ("types", "counter"))):
        unit = root / name
        args = [
            "compile", "-c", str(source / f"{name}.py"), "--source-root",
            str(source), "--package-prefix", "preview", "--ir", "sac", "-o", str(unit),
        ]
        for provider in imports:
            args += ["-I", str(units[provider])]
        public._cli(*args)
        units[name] = unit
    finals = []
    for index, order in enumerate((list(units.values()), list(reversed(units.values())))):
        package = root / f"gfir-{index}"
        final = root / f"final-{index}.ac"
        public._cli(
            "link", *(str(unit) for unit in order), "--top", "preview.design_top.DesignTop",
            "--target", "gfir", "-o", str(package),
        )
        public._cli("link", "--from-gfir", str(package), "--target", "final", "-o", str(final))
        finals.append(final)
    shutil.rmtree(source)
    for unit in units.values():
        shutil.rmtree(unit)
    return tuple(finals)


def test_source_parts_preserve_ownership_and_repeatable_emission_after_unit_reorder(
    saved_design: tuple[Path, Path], tmp_path: Path,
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
    saved_design: tuple[Path, Path], tmp_path: Path, mutation: str, diagnostic: str,
) -> None:
    original = saved_design[0]
    text = original.read_text(encoding="utf-8")
    if mutation == "bad-stage":
        before, after = 'ac.stage = "final"', 'ac.stage = "source"'
    elif mutation == "unsafe-source-owner":
        before, after = 'path = "counter.py"', 'path = "../counter.py"'
    else:
        before, after = (
            'entry = {callee = @preview.design_top.DesignTop',
            'entry = {callee = @preview.design_top.Unknown',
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
            "emit", str(invalid), "--target", "cpp", "-o", str(destination), *replace, expected=1,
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
        "@module\ndef Top(a: bool, b: bool) -> {\"left_out\": bool, \"right_out\": bool}:\n"
        "    left = First(a)\n"
        "    right = Second(b)\n"
        "    return {\"left_out\": left, \"right_out\": right}\n",
        encoding="utf-8",
    )
    units = []
    for name in (*paths, "top.py"):
        output = tmp_path / Path(name).stem
        args = [
            "compile", "-c", str(source / name), "--source-root", str(source),
            "--package-prefix", "demo", "--ir", "sac", "-o", str(output),
        ]
        if name == "top.py":
            for provider in units:
                args += ["-I", str(provider)]
        public._cli(*args)
        units.append(output)
    final = tmp_path / "top.ac"
    public._cli("link", *(str(unit) for unit in units), "--top", "demo.top.Top", "--target", "final", "-o", str(final))
    for target in ("cpp", "verilog"):
        output = tmp_path / target
        emitted = public._cli(
            "emit", str(final), "--target", target, "-o", str(output), expected=1,
        )
        assert not emitted.stdout
        assert "emitted hardware name collision" in emitted.stderr
        assert not output.exists()
