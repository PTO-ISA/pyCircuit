"""Public source compiler compile/link/emit flow from a saved final artifact."""

from __future__ import annotations

import hashlib
import json
import os
import shutil
import subprocess
import sys
from pathlib import Path
from typing import Any

import pytest
import test_source_preview_workflow as preview

pytestmark = pytest.mark.system

ROOT = Path(__file__).resolve().parents[2]
FIXTURE = ROOT / "tests/integration/public-driver"
NATIVE_DEFAULT = ROOT / ".pycircuit_out/source-root"
INSTALL_DEFAULT = ROOT / ".pycircuit_out/source-candidate-install"


def _native() -> Path:
    return Path(os.environ.get("PYCIRCUIT_NATIVE_BUILD", NATIVE_DEFAULT)).resolve()


def _install() -> Path:
    return Path(os.environ.get("PYCIRCUIT_COMPILER_INSTALL", INSTALL_DEFAULT)).resolve()


def _environment() -> dict[str, str]:
    native = _native()
    environment = os.environ.copy()
    environment.update(
        {
            "PYCIRCUIT_NATIVE_BUILD": str(native),
            "PYCIRCUIT_SOURCE_COMPILER": str(native / "bin/pycircuit-source-unit"),
            "PYCIRCUIT_LINKER": str(native / "bin/pycircuit-link"),
            "PYCIRCUIT_EMITTER": str(native / "bin/pycircuit-emit"),
        }
    )
    environment.setdefault("PYCIRCUIT_OPT", str(native / "bin/pycircuit-opt"))
    package_root = str(ROOT / "python")
    environment["PYTHONPATH"] = os.pathsep.join(
        item for item in (package_root, environment.get("PYTHONPATH", "")) if item
    )
    return environment


def _cli(*args: str, expected: int = 0) -> subprocess.CompletedProcess[str]:
    command = [sys.executable, "-m", "pycircuit.cli", *args]
    result = subprocess.run(
        command,
        cwd=ROOT,
        env=_environment(),
        text=True,
        capture_output=True,
        check=False,
        timeout=900,
    )
    assert result.returncode == expected, (
        f"command returned {result.returncode}, expected {expected}: {command!r}\n"
        f"stdout:\n{result.stdout}\nstderr:\n{result.stderr}"
    )
    return result


def _compile_link(source: Path, output: Path, package: str) -> Path:
    for name in ("counter.py", "design_top.py"):
        path = source / name
        path.write_text(
            path.read_text(encoding="utf-8").replace("source_public.", package + "."),
            encoding="utf-8",
        )
    units = output / "units"
    units.mkdir(parents=True, exist_ok=True)
    by_name = {
        name: units / Path(name).stem
        for name in ("types.py", "counter.py", "design_top.py")
    }
    for name in ("types.py", "counter.py", "design_top.py"):
        command = [
            "compile",
            "-c",
            str(source / name),
            "--source-root",
            str(source),
            "--package-prefix",
            package,
            "-o",
            str(by_name[name]),
        ]
        if name == "counter.py":
            command.extend(("-I", str(by_name["types.py"])))
        elif name == "design_top.py":
            command.extend(
                ("-I", str(by_name["types.py"]), "-I", str(by_name["counter.py"]))
            )
        _cli(*command)
    final = output / "final.ac"
    _cli(
        "link",
        "--target",
        "final",
        *(str(by_name[name]) for name in ("types.py", "counter.py", "design_top.py")),
        "--top",
        f"{package}.design_top.DesignTop",
        "-o",
        str(final),
    )
    return final


def _tree(path: Path) -> dict[str, bytes]:
    return {
        item.relative_to(path).as_posix(): item.read_bytes()
        for item in path.rglob("*")
        if item.is_file()
    }


def _receipt(path: Path) -> dict[str, Any]:
    return json.loads((path / "generated.json").read_text(encoding="utf-8"))


def _assert_source_maps_match(cpp: Path, rtl: Path) -> None:
    left, right = _receipt(cpp), _receipt(rtl)
    assert right["root_rtl_name"] == "pyc_root"
    assert "root_rtl_name" not in left
    assert "module " + right["root_rtl_name"] in (rtl / "design_top.sv").read_text()
    ports = json.loads((rtl / "ports.json").read_text())
    cpp_ports = json.loads((cpp / "ports.json").read_text())
    assert cpp_ports["target"] == "cpp" and cpp_ports["controls"] == []
    assert ports["target"] == "verilog"
    assert {
        key: value for key, value in ports.items() if key not in {"target", "controls"}
    } == {
        key: value
        for key, value in cpp_ports.items()
        if key not in {"target", "controls"}
    }
    assert ports["schema_version"] == 1
    assert len(ports["inputs"]) == 2 and ports["outputs"] == []
    assert ports["domains"] == {"clock": 0, "reset": 1}
    assert all(row["width"] == 1 for row in ports["inputs"])
    assert {row["role"] for row in ports["controls"]} == {
        "phase",
        "commit_permission",
        "check_complete",
        "sampling_error",
        "local_error",
    }
    left_groups = {
        tuple(sorted(group["source"].items())): group for group in left["source_groups"]
    }
    right_groups = {
        tuple(sorted(group["source"].items())): group
        for group in right["source_groups"]
    }
    assert left_groups.keys() == right_groups.keys()
    assert {key[1][1] for key in left_groups} == {
        "counter.py",
        "design_top.py",
        "types.py",
    }

    def maps(output: Path, groups: dict) -> dict[tuple, dict[str, Any]]:
        files = {row["path"]: row["role"] for row in _receipt(output)["files"]}
        result = {}
        for owner, group in groups.items():
            maps_in_group = [
                name for name in group["files"] if files[name] == "source-map"
            ]
            assert len(maps_in_group) == 1
            map_path = maps_in_group[0]
            value = json.loads((output / map_path).read_text(encoding="utf-8"))
            assert value["source"] == group["source"]
            assert value["generated_files"] == sorted(
                (name for name in group["files"] if name != map_path),
                key=lambda name: name.encode("utf-8"),
            )
            assert [row["path"] for row in _receipt(output)["files"]].count(
                map_path
            ) == 1
            result[owner] = value
        return result

    cpp_maps = maps(cpp, left_groups)
    rtl_maps = maps(rtl, right_groups)
    assert cpp_maps.keys() == rtl_maps.keys()
    for owner in cpp_maps:
        assert cpp_maps[owner]["source"] == rtl_maps[owner]["source"]
        assert cpp_maps[owner]["origins"] == rtl_maps[owner]["origins"]
    # The declaration source owns no generated RTL hardware, but still has its
    # final-IR inventory and source-map group.
    types_owner = next(key for key in right_groups if key[1][1] == "types.py")
    assert rtl_maps[types_owner]["generated_files"] == []


def _emit(
    final: Path, target: str, output: Path, *, replace: bool = False, expected: int = 0
):
    args = ["emit", str(final), "--target", target, "-o", str(output)]
    if replace:
        args.append("--replace")
    return _cli(*args, expected=expected)


def _assert_counter_trace(
    payload: bytes,
    *,
    children: dict[str, tuple[int, int]],
    event: str,
    report: str,
) -> None:
    """Independent old-Q oracle: child captures input; parent captures old count."""
    assert payload.endswith(b"\n"), "incomplete JSONL trace"
    lines = payload.decode("utf-8").splitlines()
    trailer = next(
        (i for i, line in enumerate(lines) if not line.startswith("{")), len(lines)
    )
    if trailer != len(lines):
        # Both supported simulators append a finish notice after the JSON result.
        if lines[trailer].startswith("- "):
            assert lines[trailer].endswith(": Verilog $finish")
            assert all(
                line.startswith(
                    ("- Verilator: ", "- S i m u l a t i o n   R e p o r t: ")
                )
                for line in lines[trailer + 1 :]
            )
        else:
            import re

            assert re.fullmatch(
                r".+:\d+: \$finish called at \d+ \([^)]+\)", lines[trailer]
            )
            assert trailer == len(lines) - 1
    records, result = preview._oracle().parse_jsonl(
        ("\n".join(lines[:trailer]) + "\n").encode("utf-8")
    )
    assert result["kind"] == "result"
    assert result["status"] == "TERMINATED" and result["error"] is None
    assert result["reset_semantics"] == "strict"
    assert result["epoch_time"] == "6"
    views: dict[int, dict[tuple[str, str], int]] = {}
    last_epoch = -1
    for row in records:
        assert row["kind"] in {"log", "report"}
        epoch = int(row["evaluation_epoch"])
        assert last_epoch <= epoch < 6
        last_epoch = epoch
        assert row["commit_epoch"] == str(epoch + 1)
        assert row["instance"] in children
        assert len(row["values"]) == 1
        value = row["values"][0]
        assert value["kind"] == "integer"
        assert type(value["value"]) is str and value["value"].isdecimal()
        number = int(value["value"])
        assert 0 <= number < 256
        if row["kind"] == "log":
            assert row["spec"] == {
                "event": event,
                "items": [{"kind": "value", "ordinal": 0}],
                "level": "info",
            }
        else:
            assert row["spec"] == {"name": report}
        key = (row["instance"], row["kind"])
        bucket = views.setdefault(epoch, {})
        assert key not in bucket
        bucket[key] = number
    assert list(views) == list(range(6))
    for epoch, actual in views.items():
        cycle = epoch // 2
        expected = {}
        for child, (incoming, outgoing) in children.items():
            expected[(child, "log")] = (outgoing, 0, incoming)[cycle]
            expected[(child, "report")] = (0, incoming, incoming)[cycle]
        assert actual == expected
    gauges = [row for row in result["statistics"] if row["name"] == report]
    assert sorted((row["object_path"], row["value"]) for row in gauges) == sorted(
        (child, values[0]) for child, values in children.items()
    )
    runtime_rows = [
        row for row in result["statistics"] if row["object_path"] == "@runtime"
    ]
    assert len(runtime_rows) == 2
    runtime = {row["name"]: row for row in runtime_rows}
    assert runtime["cycles"]["kind"] == "counter"
    assert runtime["cycles"]["value"] == 6
    assert runtime["stop_reason"]["kind"] == "gauge"
    assert runtime["stop_reason"]["value"] == 0


def _assert_design_top_events(payload: bytes) -> None:
    _assert_counter_trace(
        payload,
        children={"root/left": (3, 100), "root/right": (10, 200)},
        event="counter_tick",
        report="count",
    )


def test_root_port_map_uses_verified_packing_and_identifier_names(
    tmp_path: Path,
) -> None:
    source = tmp_path / "layout.py"
    source.write_text(
        """import pycircuit as ac
@ac.struct
class Packet:
    first: ac.u5
    second: ac.bits[65]
@ac.module
def Top(input: ac.u5, pyc_696e707574: ac.bits[65]) -> tuple[ac.u5, Packet]:
    return input, Packet(first=input, second=pyc_696e707574)
"""
    )
    unit, final = tmp_path / "unit", tmp_path / "final.ac"
    _cli(
        "compile",
        "-c",
        str(source),
        "--source-root",
        str(tmp_path),
        "--package-prefix",
        "ports",
        "-o",
        str(unit),
    )
    _cli(
        "link",
        "--target",
        "final",
        str(unit),
        "--top",
        "ports.layout.Top",
        "-o",
        str(final),
    )
    maps = []
    for target in ("cpp", "verilog"):
        output = tmp_path / target
        _emit(final, target, output)
        ports = json.loads((output / "ports.json").read_text())
        maps.append(ports)
        assert ports["domains"] == {"clock": None, "reset": None}
        assert ports["controls"] == []
        assert [row["width"] for row in ports["inputs"]] == [5, 65]
        wires = [row["wire"] for row in ports["inputs"]]
        assert wires[0] == "pyc_696e707574" and wires[0] != wires[1]
        assert [row["width"] for row in ports["outputs"]] == [5, 70]
        assert all(row["availability"] is None for row in ports["outputs"])
        fields = {
            tuple(row["path"]): (row["low"], row["width"])
            for row in ports["outputs"][1]["fields"]
        }
        assert fields == {("first",): (65, 5), ("second",): (0, 65)}
        if target == "verilog":
            wrapper = (output / "design_top.sv").read_text()
            for wire in wires:
                assert wire in wrapper
    assert {k: v for k, v in maps[0].items() if k != "target"} == {
        k: v for k, v in maps[1].items() if k != "target"
    }


def test_public_emit_uses_saved_final_for_both_targets_and_runs_installed_runtime(
    tmp_path: Path,
) -> None:
    source = tmp_path / "source"
    shutil.copytree(FIXTURE / "src", source)
    shutil.copytree(FIXTURE / "configs", tmp_path / "configs")
    workspace = tmp_path / "published"
    final = _compile_link(source, workspace, "source_public")

    # Emit in new CLI processes after the Python source and every source-unit
    # body/header have disappeared; the final artifact is the complete input.
    shutil.rmtree(source)
    shutil.rmtree(workspace / "units")
    cpp, rtl = tmp_path / "generated-cpp", tmp_path / "generated-verilog"
    _emit(final, "cpp", cpp)
    _emit(final, "verilog", rtl)
    _assert_source_maps_match(cpp, rtl)

    install = _install()
    if not (install / "share/pycircuit/cmake/pycircuitConfig.cmake").is_file():
        pytest.fail(
            f"source compiler generated CMake needs the installed Runtime package at {install}"
        )
    runners: dict[str, Path] = {}
    for target, generated in (("cpp", cpp), ("verilog", rtl)):
        build = tmp_path / f"build-{target}"
        command = [
            "cmake",
            "-S",
            str(generated),
            "-B",
            str(build),
            "-G",
            "Ninja",
            "-DCMAKE_PREFIX_PATH=" + str(install),
        ]
        configured = subprocess.run(
            command, text=True, capture_output=True, check=False, timeout=180
        )
        assert configured.returncode == 0, f"{configured.stdout}\n{configured.stderr}"
        built = subprocess.run(
            [
                "cmake",
                "--build",
                str(build),
                "--target",
                "pycircuit_sim",
                "--parallel",
                "4",
            ],
            text=True,
            capture_output=True,
            check=False,
            timeout=900,
        )
        assert built.returncode == 0, f"{built.stdout}\n{built.stderr}"
        runner = build / "bin/pycircuit_sim"
        if os.name == "nt":
            runner = runner.with_suffix(".exe")
        assert runner.is_file()
        runners[target] = runner
        if target == "cpp":
            library = build / (
                "pycircuit_modules.lib" if os.name == "nt" else "libpycircuit_modules.a"
            )
            assert library.is_file()

    for target, runner in runners.items():
        events = tmp_path / f"{target}-events.jsonl"
        arguments = ["--cycles", "3"] if target == "cpp" else ["+cycles=3"]
        run = subprocess.run(
            [str(runner), *arguments],
            text=True,
            capture_output=True,
            check=False,
            timeout=120,
        )
        assert run.returncode == 0, f"{target}: {run.stdout}\n{run.stderr}"
        # This oracle contains explicit expected event values and epochs; it
        # does not infer correctness from cross-backend agreement.
        events.write_text(run.stdout, encoding="utf-8")
        _assert_design_top_events(events.read_bytes())


def test_structured_link_publishes_verified_final_for_both_emitters(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch
) -> None:
    source = ROOT / "examples/hello_counter/hello_counter.py"
    unit = tmp_path / "counter-unit"
    _cli(
        "compile",
        "-c",
        str(source),
        "--source-root",
        str(source.parent),
        "--package-prefix",
        "structured_public",
        "-o",
        str(unit),
    )
    link = (
        "link",
        str(unit),
        "--top",
        "structured_public.hello_counter.HelloCounter",
    )
    gfir = tmp_path / "gfir"
    _cli(*link, "--target", "gfir", "-o", str(gfir))
    design = (gfir / "design.gfir.mlir").read_bytes()
    manifest = json.loads((gfir / "gfir.json").read_text(encoding="utf-8"))
    assert manifest["design"]["sha256"] == hashlib.sha256(design).hexdigest()

    final = tmp_path / "final.ac"
    link_final = (*link, "--target", "final", "-o", str(final))
    _cli(*link_final)
    baseline = final.read_bytes()
    _cli(*link_final, "--replace")
    assert final.read_bytes() == baseline

    _cli("link", "--from-gfir", str(gfir), "--verify-only")
    saved_link = ("--target", "final", "-o", str(final), "--replace")
    _cli("link", "--from-gfir", str(gfir), *saved_link)
    assert final.read_bytes() == baseline

    portable = tmp_path / "portable-gfir"
    shutil.copytree(gfir, portable)
    _cli("link", "--from-gfir", str(portable), "--verify-only")
    manifest["design"]["sha256"] = "0" * 64
    (portable / "gfir.json").write_text(json.dumps(manifest), encoding="utf-8")
    failed = _cli("link", "--from-gfir", str(portable), *saved_link, expected=1)
    assert "structured design does not match gfir.json" in failed.stderr
    assert final.read_bytes() == baseline

    for target in ("cpp", "verilog"):
        output = tmp_path / target
        _emit(final, target, output)
        assert _receipt(output)["entry_source"] == {
            "package": "structured_public",
            "path": "hello_counter.py",
        }

    with monkeypatch.context() as selection:
        selection.setenv("PYCIRCUIT_OPT", str(tmp_path / "missing-optimizer"))
        failed = _cli(*link_final, "--replace", expected=1)
        assert "PYCIRCUIT_OPT" in failed.stderr
        assert final.read_bytes() == baseline

    # A valid GFIR with the same owner cannot impersonate a published final.
    final.write_bytes(design)
    failed = _cli(*link_final, "--replace", expected=1)
    assert "expected a final HWIR file" in failed.stderr
    assert final.read_bytes() == design


@pytest.mark.skipif(os.name == "nt", reason='Windows filenames cannot contain "')
def test_portable_gfir_authenticates_the_complete_source_inventory(
    tmp_path: Path,
) -> None:
    source = tmp_path / "source"
    source.mkdir()
    (source / "counter.py").write_text(
        "import pycircuit as ac\n\n"
        "@ac.module\n"
        "def Counter(clock: ac.u1, reset: ac.u1, step: ac.u8) -> ac.u8:\n"
        "    return step\n",
        encoding="utf-8",
    )
    for name in ('a".py', "a-.py"):
        (source / name).write_text("# Admitted empty unit.\n", encoding="utf-8")
    units = []
    for index, name in enumerate(("counter.py", 'a".py', "a-.py")):
        unit = tmp_path / f"unit-{index}"
        _cli(
            "compile",
            "-c",
            str(source / name),
            "--source-root",
            str(source),
            "--package-prefix",
            "saved",
            "-o",
            str(unit),
        )
        units.append(str(unit))
    binding = ("--top", "saved.counter.Counter")
    package, reversed_order = tmp_path / "gfir", tmp_path / "reversed"
    for target, inputs in ((package, units), (reversed_order, list(reversed(units)))):
        _cli("link", *binding, *inputs, "--target", "gfir", "-o", str(target))
    portable = tmp_path / "portable"
    shutil.copytree(package, portable)
    names = {"gfir.json", "design.gfir.mlir"}
    before = {name: (portable / name).read_bytes() for name in names}
    assert {name: (reversed_order / name).read_bytes() for name in names} == before
    owners = json.loads(before["gfir.json"])["sources"]
    assert owners == [
        {"source": {"package": "saved", "path": path}}
        for path in ("a-.py", 'a".py', "counter.py")
    ]
    shutil.rmtree(source)
    for unit in (*map(Path, units), package, reversed_order):
        shutil.rmtree(unit)

    final = tmp_path / "final.ac"
    saved = ("link", "--from-gfir", str(portable))
    _cli(*saved, "--verify-only")
    _cli(*saved, "--target", "final", "-o", str(final))
    published = final.read_bytes()
    for option in (
        ("--top", "saved.counter.Counter"),
        ("--target", "final"),
        ("--reset-semantics", "strict"),
        ("--parameters", "absent.json"),
    ):
        _cli(*saved, "--verify-only", *option, expected=2)
    assert {name: (portable / name).read_bytes() for name in names} == before

    for change, diagnostic in (
        ("owners", "source owners do not match"),
        ("duplicate", "invalid or repeated source owner"),
        ("root", "structured design does not match"),
        ("missing", "GFIR program file set is not closed"),
        ("extra", "GFIR program file set is not closed"),
    ):
        broken = tmp_path / change
        shutil.copytree(portable, broken)
        if change in {"owners", "duplicate", "root"}:
            record = json.loads(before["gfir.json"])
            if change == "owners":
                record["sources"].pop()
            elif change == "duplicate":
                record["sources"].append(record["sources"][0])
            else:
                record["root"] = "@saved.counter.Other"
            (broken / "gfir.json").write_text(json.dumps(record), encoding="utf-8")
        elif change == "missing":
            (broken / "design.gfir.mlir").unlink()
        else:
            (broken / "unlisted.ac").write_text("unlisted", encoding="utf-8")
        outcome = _cli(
            "link",
            "--from-gfir",
            str(broken),
            "--target",
            "final",
            "-o",
            str(final),
            "--replace",
            expected=1,
        )
        assert diagnostic in outcome.stderr
        native = subprocess.run(
            [
                str(_native() / "bin/pycircuit-link"),
                "--verify-only",
                "--design",
                str(broken),
            ],
            capture_output=True,
            text=True,
            check=False,
        )
        assert native.returncode != 0 and diagnostic in native.stderr
        assert final.read_bytes() == published


def test_installed_default_rejects_retired_paths_and_legacy_unit_receipt(tmp_path):
    source = tmp_path / "counter.py"
    source.write_text(
        "import pycircuit as ac\n"
        "@ac.module\n"
        "def Counter(value: ac.u8) -> ac.u8:\n"
        "    return value\n",
        encoding="utf-8",
    )
    unit = tmp_path / "unit"
    final = tmp_path / "counter.ac"
    root = "retire.counter.Counter"
    _cli(
        "compile",
        "-c",
        str(source),
        "--source-root",
        str(tmp_path),
        "--package-prefix",
        "retire",
        "-o",
        str(unit),
    )
    receipt_path = unit / "unit.json"
    receipt = json.loads(receipt_path.read_text(encoding="utf-8"))
    assert receipt["kind"] == "pycircuit-acir-unit"
    assert (unit / receipt["files"]["body"]).suffix == ".acir"
    _cli("link", str(unit), "--top", root, "-o", str(final))
    original = final.read_bytes()
    assert b'ac.stage = "final"' in original
    result = _cli("link", "--from-anchor", str(unit), "--verify-only", expected=2)
    assert "--from-anchor" in result.stderr

    gfir = tmp_path / "gfir"
    _cli("link", str(unit), "--top", root, "--target", "gfir", "-o", str(gfir))
    manifest_path = gfir / "gfir.json"
    manifest = json.loads(manifest_path.read_text(encoding="utf-8"))
    assert manifest["kind"] == "pycircuit-gfir"
    _cli("link", "--from-gfir", str(gfir), "--verify-only")
    manifest["kind"] = "pycircuit-structured-gfir"
    manifest_path.write_text(json.dumps(manifest), encoding="utf-8")
    _cli("link", "--from-gfir", str(gfir), "--verify-only", expected=1)

    receipt["kind"] = "pycircuit-structured-source-unit"
    receipt_path.write_text(json.dumps(receipt), encoding="utf-8")
    result = _cli(
        "link",
        str(unit),
        "--top",
        root,
        "-o",
        str(final),
        "--replace",
        expected=1,
    )
    assert "source-unit receipt kind is invalid" in result.stderr
    assert final.read_bytes() == original

    optimizer = (
        _native()
        / "bin"
        / ("pycircuit-opt.exe" if os.name == "nt" else "pycircuit-opt")
    )
    result = subprocess.run(
        [str(optimizer), "--help"],
        text=True,
        capture_output=True,
        check=True,
    )
    assert "--gfir-to-hwir" in result.stdout
    assert "--ac-verify-hardware" in result.stdout
    dialects = next(
        line.partition(":")[2].strip().split(", ")
        for line in result.stdout.splitlines()
        if line.startswith("Available Dialects:")
    )
    assert {"ac", "gfir"} <= set(dialects)
    assert "sac" not in dialects
    body = (unit / receipt["files"]["body"]).read_text(encoding="utf-8")
    assert "ac.source.module " in body
    legacy_body = tmp_path / "retired-spelling.mlir"
    legacy_body.write_text(
        body.replace("ac.source.module ", "sac.module ", 1), encoding="utf-8"
    )
    rejected = subprocess.run(
        [str(optimizer), str(legacy_body)],
        capture_output=True,
        text=True,
        check=False,
    )
    assert rejected.returncode != 0 and "sac.module" in rejected.stderr
    for retired in (
        "--ac-route-transactions",
        "--ac-lower-transactions",
        "--ac-verify-routed",
        "--ac-infer-source-bindings",
        "--sac-lower-python-source",
        "--sac-infer-source-bindings",
    ):
        assert retired not in result.stdout


def test_emit_rejections_preserve_managed_and_unmanaged_outputs(tmp_path: Path) -> None:
    source = tmp_path / "source"
    shutil.copytree(FIXTURE / "src", source)
    final = _compile_link(source, tmp_path / "primary", "source_public")
    cpp = tmp_path / "managed-cpp"
    _emit(final, "cpp", cpp)
    baseline = _tree(cpp)

    corrupt = tmp_path / "invalid-final.ac"
    corrupt.write_text("this is not verified final MLIR\n", encoding="utf-8")
    _emit(corrupt, "cpp", cpp, replace=True, expected=1)
    assert _tree(cpp) == baseline

    # The same generated owner includes the target in its publication identity.
    _emit(final, "verilog", cpp, replace=True, expected=1)
    assert _tree(cpp) == baseline

    alternate = tmp_path / "alternate-source"
    shutil.copytree(FIXTURE / "src", alternate)
    other_final = _compile_link(alternate, tmp_path / "alternate", "source_other")
    _emit(other_final, "cpp", cpp, replace=True, expected=1)
    assert _tree(cpp) == baseline

    unmanaged = tmp_path / "unmanaged"
    unmanaged.mkdir()
    (unmanaged / "keep.txt").write_text("user data", encoding="utf-8")
    unmanaged_before = _tree(unmanaged)
    _emit(final, "cpp", unmanaged, replace=True, expected=1)
    assert _tree(unmanaged) == unmanaged_before

    target = tmp_path / "symlink-target"
    target.mkdir()
    (target / "keep.txt").write_text("linked user data", encoding="utf-8")
    symlink = tmp_path / "symlink-output"
    symlink.symlink_to(target, target_is_directory=True)
    _emit(final, "cpp", symlink, replace=True, expected=1)
    assert symlink.is_symlink()
    assert _tree(target) == {"keep.txt": b"linked user data"}


def test_emit_rejects_a_non_replace_unmanaged_destination(tmp_path: Path) -> None:
    source = tmp_path / "source"
    shutil.copytree(FIXTURE / "src", source)
    final = _compile_link(source, tmp_path / "published", "source_public")
    destination = tmp_path / "existing"
    destination.mkdir()
    marker = destination / "keep.txt"
    marker.write_text("leave intact", encoding="utf-8")
    before = hashlib.sha256(marker.read_bytes()).digest()

    _emit(final, "cpp", destination, expected=1)

    assert hashlib.sha256(marker.read_bytes()).digest() == before


def test_emit_rejects_nested_output_without_poisoning_final_publication_control(
    tmp_path: Path,
) -> None:
    source = tmp_path / "source"
    shutil.copytree(FIXTURE / "src", source)
    final = _compile_link(source, tmp_path / "published", "source_public")
    final_control = final.parent / f".{final.name}.pycircuit-publication"
    before = _tree(final_control)
    nested_output = final_control / "evil"

    _emit(final, "cpp", nested_output, expected=1)

    assert _tree(final_control) == before
    assert not nested_output.exists()
    assert not (final_control / ".evil.pycircuit-publication").exists()

    normal_output = tmp_path / "normal-generated"
    _emit(final, "cpp", normal_output)
    assert (normal_output / "generated.json").is_file()
