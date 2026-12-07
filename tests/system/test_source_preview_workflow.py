"""Build and run installed preview backends from one published Structured program."""

from __future__ import annotations

import hashlib
import importlib.util
import json
import os
import re
import shutil
import subprocess
import sys
from pathlib import Path
from types import ModuleType
from typing import Any

import pytest

pytestmark = pytest.mark.system

ROOT = Path(__file__).resolve().parents[2]
FIXTURE = ROOT / "tests/integration/source-preview"
MATERIALIZER = ROOT / "tools/materialize_source_preview.py"
_ORACLE: ModuleType | None = None
_RESET_REPLAY_SOURCE = r"""#include "gfsim/SimExecutor.h"
#include "pycircuit_system.hpp"
#include <fstream>
#include <iostream>
#include <iterator>
#include <string>
#include <vector>
static void drive(pyc_dut &dut, unsigned epoch) {
  auto bit = [](bool value) { return gfsim::wire<gfsim::Bits<1>>::known(
      gfsim::Bits<1>{value ? 1u : 0u}); };
  dut.drive({bit((epoch & 1u) != 0u), bit(false)});
}

struct ReplaySnapshot {
  std::vector<::gfsim::CommittedEventSlot> events;
  std::vector<::gfsim::GaugeSnapshot> gauges;
  std::string statistics;
  std::string error;
  bool operator==(const ReplaySnapshot &) const = default;
};

static bool collect(::gfsim::SimExecutor &executor,
                    ::gfsim::ObservationSlots &observations,
                    ReplaySnapshot &snapshot) {
  auto gauges = observations.Gauges();
  snapshot.gauges.assign(gauges.begin(), gauges.end());
  PycircuitModelBufferV1 statistics{};
  if (executor.StatisticsJson(&statistics) != PYCIRCUIT_MODEL_STATUS_V1_OK ||
      !statistics.data || !statistics.size)
    return false;
  snapshot.statistics.assign(reinterpret_cast<const char *>(statistics.data),
                              static_cast<std::size_t>(statistics.size));
  PycircuitModelBufferV1 error{};
  if (executor.LastError(&error) != PYCIRCUIT_MODEL_STATUS_V1_OK)
    return false;
  if (error.data && error.size)
    snapshot.error.assign(reinterpret_cast<const char *>(error.data),
                          static_cast<std::size_t>(error.size));
  else
    snapshot.error.clear();
  return true;
}

static bool runThree(pyc_dut &dut, ::gfsim::SimExecutor &executor,
                     ::gfsim::ObservationSlots &observations,
                     ReplaySnapshot &snapshot) {
  snapshot.events.clear();
  for (unsigned index = 0; index < 6; ++index) {
    drive(dut, index);
    PycircuitModelStepResultV1 result{sizeof(PycircuitModelStepResultV1)};
    if (executor.Step(&result) != PYCIRCUIT_MODEL_STATUS_V1_OK)
      return false;
    auto events = observations.Events();
    snapshot.events.insert(snapshot.events.end(), events.begin(), events.end());
    if (index < 5 && result.state != PYCIRCUIT_MODEL_STEP_V1_RUNNING)
      return false;
    if (index == 5 && result.state != PYCIRCUIT_MODEL_STEP_V1_TERMINATED)
      return false;
  }
  if (executor.cycles() != 6 ||
      executor.state() != ::gfsim::SimExecutorState::Completed)
    return false;
  return collect(executor, observations, snapshot);
}

static bool runFailureThenRefusedStep(
    pyc_dut &dut, ::gfsim::SimExecutor &executor,
    ::gfsim::ObservationSlots &observations,
    ReplaySnapshot &snapshot) {
  snapshot.events.clear();
  for (unsigned epoch = 0; epoch < 2; ++epoch) {
    drive(dut, epoch);
    PycircuitModelStepResultV1 first{sizeof(PycircuitModelStepResultV1)};
    if (executor.Step(&first) != PYCIRCUIT_MODEL_STATUS_V1_OK ||
        first.state != PYCIRCUIT_MODEL_STEP_V1_RUNNING || first.epoch_time != epoch + 1)
      return false;
    auto committed = observations.Events();
    snapshot.events.insert(snapshot.events.end(), committed.begin(), committed.end());
  }
  drive(dut, 2);
  PycircuitModelStepResultV1 failed{sizeof(PycircuitModelStepResultV1)};
  if (executor.Step(&failed) != PYCIRCUIT_MODEL_STATUS_V1_RUNTIME_FAILURE ||
      failed.state != PYCIRCUIT_MODEL_STEP_V1_FAILED || failed.epoch_time != 2 ||
      executor.cycles() != 2 || !collect(executor, observations, snapshot) ||
      snapshot.error.empty())
    return false;

  const std::string latchedError = snapshot.error;
  PycircuitModelStepResultV1 refused{sizeof(PycircuitModelStepResultV1),
                                   PYCIRCUIT_MODEL_STEP_V1_RUNNING, 77, 88, 99};
  if (executor.Step(&refused) != PYCIRCUIT_MODEL_STATUS_V1_INVALID_STATE ||
      refused.state != PYCIRCUIT_MODEL_STEP_V1_RUNNING ||
      refused.epoch_time != 77 || refused.epoch_delta != 88 ||
      refused.reserved != 99 || executor.cycles() != 2)
    return false;
  PycircuitModelBufferV1 repeatedError{};
  if (executor.LastError(&repeatedError) != PYCIRCUIT_MODEL_STATUS_V1_OK ||
      !repeatedError.data || repeatedError.size == 0 ||
      std::string(reinterpret_cast<const char *>(repeatedError.data),
                  static_cast<std::size_t>(repeatedError.size)) != latchedError)
    return false;
  return true;
}

int main(int argc, char **argv) {
  if (argc != 3) return 2;
  std::ifstream configFile(argv[1], std::ios::binary);
  if (!configFile) return 2;
  std::string config((std::istreambuf_iterator<char>(configFile)),
                     std::istreambuf_iterator<char>());
  auto metadata = pyc_observation_metadata();
  std::vector<::gfsim::ReportGaugeDescriptor> reports;
  for (const auto &entry : metadata)
    if (entry.kind == "report")
      reports.push_back({entry.stableOrdinal, entry.instance, entry.reportName});

  pyc_dut dut;
  drive(dut, 0);
  ::gfsim::SimExecutor executor(dut.system(), dut.observations(), reports);
  if (!executor.created()) return 3;
  auto configBytes = reinterpret_cast<const std::uint8_t *>(config.data());
  if (executor.ConfigureJson(configBytes, config.size()) !=
          PYCIRCUIT_MODEL_STATUS_V1_OK ||
      executor.Reset() != PYCIRCUIT_MODEL_STATUS_V1_OK)
    return 4;

  if (std::string(argv[2]) == "success") {
    ReplaySnapshot first;
    if (!runThree(dut, executor, dut.observations(), first)) return 5;
    drive(dut, 0);
    if (executor.Reset() != PYCIRCUIT_MODEL_STATUS_V1_OK || executor.cycles() != 0)
      return 6;
    ReplaySnapshot second;
    if (!runThree(dut, executor, dut.observations(), second)) return 7;
    if (!(first == second)) return 8;
    std::cout << "same-object reset replay matched\n";
    return 0;
  }
  if (std::string(argv[2]) == "failure") {
    ReplaySnapshot first;
    if (!runFailureThenRefusedStep(dut, executor, dut.observations(), first)) return 9;
    drive(dut, 0);
    if (executor.Reset() != PYCIRCUIT_MODEL_STATUS_V1_OK || executor.cycles() != 0 ||
        !dut.observations().Events().empty())
      return 10;
    ReplaySnapshot second;
    if (!runFailureThenRefusedStep(dut, executor, dut.observations(), second)) return 11;
    if (!(first == second)) return 12;
    std::cout << "same-object failure reset replay matched\n";
    return 0;
  }
  return 2;
}
"""


def _oracle() -> ModuleType:
    global _ORACLE
    if _ORACLE is None:
        path = FIXTURE / "oracle.py"
        spec = importlib.util.spec_from_file_location("source_preview_oracle", path)
        assert spec is not None and spec.loader is not None
        module = importlib.util.module_from_spec(spec)
        sys.modules[spec.name] = module
        spec.loader.exec_module(module)
        _ORACLE = module
    return _ORACLE


def _materializer_module() -> ModuleType:
    path = MATERIALIZER
    spec = importlib.util.spec_from_file_location("source_preview_materializer", path)
    assert spec is not None and spec.loader is not None
    module = importlib.util.module_from_spec(spec)
    sys.modules[spec.name] = module
    spec.loader.exec_module(module)
    return module


def _native_build() -> Path:
    return Path(
        os.environ.get("PYCIRCUIT_NATIVE_BUILD", ROOT / ".pycircuit_out/w10-pm/build")
    ).resolve()


def _runtime_prefix() -> Path:
    prefix = Path(os.environ.get("PYC_TOOLCHAIN_ROOT", _native_build())).resolve()
    assert (prefix / "share/pycircuit/cmake/pycircuitConfig.cmake").is_file()
    return prefix


def _native_helper(native: Path, name: str) -> Path:
    return native / "bin" / (f"{name}.exe" if os.name == "nt" else name)


def _require_preview_tools() -> Path:
    native = _native_build()
    for name in (
        "pycircuit-source-unit",
        "pycircuit-link",
        "pycircuit-opt",
        "pycircuit-emit",
    ):
        assert _native_helper(native, name).is_file(), name
    _runtime_prefix()
    for name in ("cmake", "ninja", "verilator"):
        assert shutil.which(name), name
    return native


def _materializer_env(native: Path) -> dict[str, str]:
    environment = os.environ.copy()
    environment["PYCIRCUIT_LINKER"] = str(_native_helper(native, "pycircuit-link"))
    return environment


def _parts_helper(native: Path) -> Path:
    return _native_helper(native, "pycircuit-emit")


def _checked(
    command: list[str], *, cwd: Path | None = None
) -> subprocess.CompletedProcess[str]:
    result = subprocess.run(
        command, cwd=cwd, text=True, capture_output=True, check=False, timeout=900
    )
    assert result.returncode == 0, (
        f"command failed ({result.returncode}): {command!r}\n"
        f"stdout:\n{result.stdout}\nstderr:\n{result.stderr}"
    )
    return result


def _configure_preview(
    build: Path,
    *,
    native: Path,
    design: str = "design_top",
) -> Path:
    command = [
        "cmake",
        "-S",
        str(FIXTURE),
        "-B",
        str(build),
        "-G",
        "Ninja",
        "-DPYCIRCUIT_REPOSITORY_ROOT=" + str(ROOT),
        "-DPYCIRCUIT_NATIVE_BUILD=" + str(native),
        "-DPYCIRCUIT_DESIGN=" + design,
        "-DPYCIRCUIT_RUNTIME_PREFIX=" + str(_runtime_prefix()),
        "-DCMAKE_EXPORT_COMPILE_COMMANDS=ON",
    ]
    _checked(command)

    return build


def _build_preview(
    build: Path,
    *,
    native: Path,
    design: str = "design_top",
) -> Path:
    _configure_preview(
        build,
        native=native,
        design=design,
    )
    _checked(
        ["cmake", "--build", str(build), "--target", "preview-build", "--parallel", "4"]
    )
    return build


def _runner(build: Path, backend: str) -> Path:
    binary = build / f"model-{backend}" / "bin" / "pycircuit_sim"
    if os.name == "nt":
        binary = binary.with_suffix(".exe")
    assert binary.is_file(), f"CMake did not produce the {backend} runner: {binary}"
    return binary


def _materialize_final(
    final: Path, output: Path, native: Path
) -> subprocess.CompletedProcess[str]:
    return subprocess.run(
        [
            sys.executable,
            str(MATERIALIZER),
            str(final),
            str(output),
            str(_parts_helper(native)),
        ],
        text=True,
        capture_output=True,
        check=False,
        timeout=180,
        env=_materializer_env(native),
    )


def _run_model(
    build: Path,
    backend: str,
    config: Path,
    *,
    events: Path | None,
    extra: tuple[str, ...] = (),
) -> subprocess.CompletedProcess[str]:
    cycles = json.loads(config.read_text(encoding="utf-8"))["max_ticks"]
    command = [str(_runner(build, backend))]
    if backend == "cpp":
        command += ["--cycles", str(cycles)]
        if events is not None:
            command += ["--events", str(events)]
    else:
        command += [f"+cycles={cycles}"]
    result = subprocess.run(
        command + list(extra), text=True, capture_output=True, check=False, timeout=60
    )
    if backend == "verilog" and events is not None:
        # Public RTL emits JSONL on stdout and simulator notices afterward.
        events.write_text(
            "".join(
                line + "\n"
                for line in result.stdout.splitlines()
                if line.startswith("{")
            ),
            encoding="utf-8",
        )
    return result


def _sha256(path: Path) -> str:
    return hashlib.sha256(path.read_bytes()).hexdigest()


def _tree_bytes(path: Path) -> dict[str, bytes]:
    return {
        item.relative_to(path).as_posix(): item.read_bytes()
        for item in path.rglob("*")
        if item.is_file()
    }


def _duplicate_report_name(text: str) -> str:
    terminal = re.compile(r'(?m)^( +["]?ac\.observe[^\n]+name = )"second"')
    mutated, count = terminal.subn(r'\g<1>"first"', text)
    assert count == 1
    return mutated


def _receipt(path: Path, target: str) -> dict[str, Any]:
    from pycircuit._publication import _publication_owner_generated
    from pycircuit._source_map import _validate_emitted_bundle

    value = json.loads((path / "generated.json").read_text(encoding="utf-8"))
    assert (value["kind"], value["target"]) == ("pycircuit-generated", target)
    assert value["entry"] == {
        "definition": '@"preview.design_top.DesignTop"',
        "arguments": [],
    }
    assert value["entry_source"] == {"package": "preview", "path": "design_top.py"}
    files = value["files"]
    assert [item["path"] for item in files] == sorted(item["path"] for item in files)
    assert len({item["path"] for item in files}) == len(files)
    _validate_emitted_bundle(
        path,
        _publication_owner_generated(
            package="preview",
            path="design_top.py",
            definition='@"preview.design_top.DesignTop"',
            target=target,
        ),
    )
    return value


def _group_map(receipt: dict[str, Any]) -> dict[str, list[str]]:
    groups = receipt["source_groups"]
    owners = [group["source"] for group in groups]
    assert len({(owner["package"], owner["path"]) for owner in owners}) == len(owners)
    declared = {file["path"] for file in receipt["files"]}
    assigned = [path for group in groups for path in group["files"]]
    assert len(assigned) == len(set(assigned))
    assert set(assigned) <= declared
    return {group["source"]["path"]: group["files"] for group in groups}


def _group_text(bundle: Path, files: list[str]) -> str:
    return "\n".join(
        (bundle / relative).read_text(encoding="utf-8") for relative in files
    )


def _module_body(rtl: str, name_fragment: str) -> tuple[str, str]:
    for match in re.finditer(r"\bmodule\s+(\w+)\s*\([^;]*?\);", rtl, re.DOTALL):
        name = match.group(1)
        if name_fragment not in name:
            continue
        end = rtl.find("endmodule", match.end())
        assert end >= 0, f"unterminated RTL module {name}"
        return name, rtl[match.end() : end]
    raise AssertionError(f"RTL module containing {name_fragment!r} was not emitted")


@pytest.fixture(scope="module")
def built_design(tmp_path_factory: pytest.TempPathFactory) -> Path:
    native = _require_preview_tools()
    build = tmp_path_factory.mktemp("source_preview-design")
    return _build_preview(build, native=native)


def test_from_source_compile_link_emit_and_both_runners_share_one_final(
    built_design: Path,
) -> None:
    units = built_design / "units"
    for stem in ("types", "counter", "design_top"):
        unit = units / stem
        assert (unit / f"{stem}.sac").is_file()
        assert (unit / f"{stem}.interface.sac").is_file()
        assert (unit / f"{stem}.d").is_file()
        assert (unit / "unit.json").is_file()
    final = built_design / "linked/design_top.ac"
    assert final.is_file()
    final_hash = _sha256(final)

    cpp_bundle = built_design / "artifacts/cpp"
    rtl_bundle = built_design / "artifacts/verilog"
    cpp_receipt = _receipt(cpp_bundle, "cpp")
    rtl_receipt = _receipt(rtl_bundle, "verilog")
    package = built_design / "structured"
    assert (package / "design.gfir.mlir").is_file()
    assert (package / "gfir.json").is_file()
    cpp_groups = _group_map(cpp_receipt)
    rtl_groups = _group_map(rtl_receipt)
    assert {"types.py", "counter.py", "design_top.py"} == set(cpp_groups)
    assert {"counter.py", "design_top.py"} <= set(rtl_groups)
    assert any(path.endswith("types.hpp") for path in cpp_groups["types.py"])
    assert not any(path.endswith(".cpp") for path in cpp_groups["types.py"])
    cpp_db = json.loads((built_design / "model-cpp/compile_commands.json").read_text())
    cpp_sources = [Path(row["file"]).name for row in cpp_db]
    for source in ("counter", "design_top"):
        assert any(
            path.endswith(f"{source}.hpp") for path in cpp_groups[source + ".py"]
        )
        assert cpp_sources.count(source + ".cpp") == 1
    assert cpp_sources.count("simulation_main.cpp") == 1
    assert (cpp_bundle / "ports.json").is_file() and (
        rtl_bundle / "ports.json"
    ).is_file()

    configs = FIXTURE / "configs"
    cpp_events = built_design / "cpp-events.jsonl"
    rtl_events = built_design / "rtl-events.jsonl"
    cpp = _run_model(
        built_design, "cpp", configs / "three-ticks.json", events=cpp_events
    )
    rtl = _run_model(
        built_design, "verilog", configs / "three-ticks.json", events=rtl_events
    )
    assert cpp.returncode == 0, cpp.stderr
    assert rtl.returncode == 0, rtl.stderr
    cpp_trace = cpp_events.read_bytes()
    rtl_trace = rtl_events.read_bytes()
    oracle = _oracle()
    oracle.assert_design_top_run(cpp_trace)
    oracle.assert_design_top_run(rtl_trace)
    oracle.assert_repeated_run_identical(cpp_trace, rtl_trace)
    oracle_command = [
        sys.executable,
        str(FIXTURE / "oracle.py"),
        str(cpp_events),
        str(rtl_events),
    ]
    oracle_run = subprocess.run(
        oracle_command,
        text=True,
        capture_output=True,
        check=False,
        timeout=30,
    )
    assert oracle_run.returncode == 0, oracle_run.stderr
    assert oracle_run.stdout == "source preview preview oracle: PASS\n"
    truncated = built_design / "truncated-events.jsonl"
    truncated.write_bytes(cpp_trace[:-1])
    rejected = subprocess.run(
        [sys.executable, str(FIXTURE / "oracle.py"), str(truncated), str(rtl_events)],
        text=True,
        capture_output=True,
        check=False,
        timeout=30,
    )
    assert rejected.returncode != 0
    assert "source preview preview oracle: FAIL" in rejected.stderr
    assert "source preview preview oracle: PASS" not in rejected.stdout
    assert (
        _sha256(final) == final_hash
    ), "both runners must consume the same linked final"

    hardware = final.read_text(encoding="utf-8")
    for name in ("left", "right", "left_output", "right_output"):
        assert f'instance_name = "{name}"' in hardware
    assert hardware.count('instance_name = "count"') == 1
    assert "ac.routed_contract" not in hardware


@pytest.mark.parametrize(
    ("design", "config", "oracle_name"),
    [
        ("hold_top", "three-ticks.json", "assert_hold_run"),
        ("zero_rule_top", "three-ticks.json", "assert_zero_rule_run"),
    ],
)
def test_public_runner_samples_clocked_hold_and_an_empty_system(
    tmp_path: Path, design: str, config: str, oracle_name: str
) -> None:
    native = _require_preview_tools()
    build = _build_preview(tmp_path / design, native=native, design=design)
    if design == "zero_rule_top":
        final = (build / "linked" / f"{design}.ac").read_text(encoding="utf-8")
        assert "ac.rule" not in final
    traces: dict[str, bytes] = {}
    oracle = _oracle()
    for backend in ("cpp", "verilog"):
        events = build / f"{backend}-events.jsonl"
        result = _run_model(
            build,
            backend,
            FIXTURE / "configs" / config,
            events=events,
        )
        assert result.returncode == 0, result.stderr
        traces[backend] = events.read_bytes()
        if oracle_name == "assert_hold_run":
            oracle.assert_hold_run(traces[backend], limit=3)
        else:
            oracle.assert_zero_rule_run(traces[backend], limit=3)
    oracle.assert_repeated_run_identical(traces["cpp"], traces["verilog"])


def test_second_tick_failure_discards_failed_epoch_observations(tmp_path: Path) -> None:
    native = _require_preview_tools()
    build = _build_preview(tmp_path / "failure", native=native, design="failure_top")
    traces = {}
    config = FIXTURE / "configs/four-ticks.json"
    for backend in ("cpp", "verilog"):
        events = tmp_path / f"failure-{backend}.jsonl"
        failed = _run_model(build, backend, config, events=events)
        assert failed.returncode != 0, failed.stdout + failed.stderr
        if backend == "cpp":
            _oracle().assert_failure_run(events.read_bytes())
            traces[backend], _ = _oracle().parse_jsonl(events.read_bytes())
        else:
            assert "check failed at epoch 2" in failed.stdout + failed.stderr
            traces[backend] = [
                json.loads(line) for line in events.read_text().splitlines()
            ]
            _oracle().assert_failure_events(traces[backend])
    assert traces["cpp"] == traces["verilog"]


def test_public_runner_defaults_and_explicit_stdout_have_identical_events(
    built_design: Path,
) -> None:
    config = FIXTURE / "configs/three-ticks.json"
    implicit = _run_model(built_design, "cpp", config, events=None)
    explicit = _run_model(built_design, "cpp", config, events=Path("-"))
    assert implicit.returncode == explicit.returncode == 0
    _oracle().assert_design_top_run(implicit.stdout.encode("utf-8"))
    assert (
        implicit.stdout == explicit.stdout and implicit.stderr == explicit.stderr == ""
    )

    # Event output may precede the cycle option; a file sink is quiet.
    events = built_design / "events-before-cycles.jsonl"
    result = _checked(
        [str(_runner(built_design, "cpp")), "--events", str(events), "--cycles", "3"]
    )
    assert result.stdout == ""
    _oracle().assert_design_top_run(events.read_bytes())


@pytest.mark.parametrize("scenario", ["success", "failure"])
def test_same_executor_reset_replays_public_cpp_model(
    built_design: Path,
    tmp_path: Path,
    scenario: str,
) -> None:
    build = built_design
    if scenario == "failure":
        build = _build_preview(
            tmp_path / "design", native=_require_preview_tools(), design="failure_top"
        )
    source = tmp_path / "reset_replay.cpp"
    source.write_text(_RESET_REPLAY_SOURCE, encoding="utf-8")
    bundle = (build / "artifacts/cpp").as_posix()
    (tmp_path / "CMakeLists.txt").write_text(
        f"""cmake_minimum_required(VERSION 3.25)
project(PreviewResetReplay LANGUAGES CXX)
add_subdirectory("{bundle}" emitted)
add_executable(reset_replay reset_replay.cpp)
target_link_libraries(reset_replay PRIVATE pycircuit_modules)
""",
        encoding="utf-8",
    )
    probe = tmp_path / "probe"
    _checked(
        [
            "cmake",
            "-S",
            str(tmp_path),
            "-B",
            str(probe),
            "-G",
            "Ninja",
            "-DCMAKE_PREFIX_PATH=" + str(_runtime_prefix()),
        ]
    )
    _checked(
        ["cmake", "--build", str(probe), "--target", "reset_replay", "--parallel", "2"]
    )
    executable = probe / ("reset_replay.exe" if os.name == "nt" else "reset_replay")
    config = tmp_path / "limits.json"
    base = (
        FIXTURE
        / "configs"
        / ("three-ticks.json" if scenario == "success" else "four-ticks.json")
    )
    limits = json.loads(base.read_text(encoding="utf-8"))
    limits["max_ticks"] *= 2
    config.write_text(json.dumps(limits, separators=(",", ":")), encoding="utf-8")
    result = _checked([str(executable), str(config), scenario])
    expected = (
        "same-object reset replay matched"
        if scenario == "success"
        else "same-object failure reset replay matched"
    )
    assert result.stdout.strip() == expected


def test_bad_configuration_and_event_sinks_fail_before_touching_outputs(
    built_design: Path, tmp_path: Path
) -> None:
    runner = _runner(built_design, "cpp")
    invalid_configs = {
        "unbounded.json": (
            '{"deadlock_window":null,"max_domain_cycles":{},"max_ticks":null,'
            '"schema":"pycircuit-model-config","version":"1"}\n'
        ),
        "unknown.json": (
            '{"deadlock_window":null,"max_domain_cycles":{},"max_ticks":3,'
            '"schema":"pycircuit-model-config","version":"1","extra":true}\n'
        ),
        "duplicate.json": (
            '{"deadlock_window":null,"max_domain_cycles":{},"max_ticks":3,'
            '"max_ticks":4,"schema":"pycircuit-model-config","version":"1"}\n'
        ),
    }
    for name, text in invalid_configs.items():
        config = tmp_path / name
        config.write_text(text, encoding="utf-8")
        sink = tmp_path / f"{name}.jsonl"
        result = subprocess.run(
            [str(runner), "--config", str(config), "--events", str(sink)],
            text=True,
            capture_output=True,
            check=False,
            timeout=30,
        )
        assert result.returncode != 0
        assert not sink.exists()

    first_sink = tmp_path / "first.jsonl"
    second_sink = tmp_path / "second.jsonl"
    duplicate = subprocess.run(
        [
            str(runner),
            "--config",
            str(FIXTURE / "configs/three-ticks.json"),
            "--events",
            str(first_sink),
            "--events",
            str(second_sink),
        ],
        text=True,
        capture_output=True,
        check=False,
        timeout=30,
    )
    assert duplicate.returncode != 0
    assert not first_sink.exists() and not second_sink.exists()

    existing = tmp_path / "existing.jsonl"
    existing.write_bytes(b"keep me")
    valid = FIXTURE / "configs/three-ticks.json"
    refused = _run_model(built_design, "cpp", valid, events=existing)
    assert refused.returncode != 0
    assert existing.read_bytes() == b"keep me"

    target = tmp_path / "target.jsonl"
    target.write_bytes(b"keep symlink target")
    link = tmp_path / "linked.jsonl"
    try:
        link.symlink_to(target)
    except (NotImplementedError, OSError):
        pytest.skip("file symlinks are unavailable")
    refused = _run_model(built_design, "cpp", valid, events=link)
    assert refused.returncode != 0
    assert link.is_symlink() and target.read_bytes() == b"keep symlink target"


def test_invalid_final_does_not_replace_existing_preview_bundles(
    built_design: Path, tmp_path: Path
) -> None:
    native = _require_preview_tools()
    artifacts = built_design / "artifacts"
    before = {
        target: _sha256(artifacts / target / "generated.json")
        for target in ("cpp", "verilog")
    }
    invalid_final = tmp_path / "invalid.ac"
    invalid_final.write_bytes(b"not a verified final hardware package\n")
    result = _materialize_final(invalid_final, artifacts, native)
    assert result.returncode != 0
    assert re.search(
        r"final|verify|design|parse|emit", result.stderr, re.I
    ), result.stderr
    after = {
        target: _sha256(artifacts / target / "generated.json")
        for target in ("cpp", "verilog")
    }
    assert after == before


def test_unmanaged_final_read_rechecks_if_publication_appears_during_snapshot(
    built_design: Path, tmp_path: Path, monkeypatch: pytest.MonkeyPatch
) -> None:
    native = _require_preview_tools()
    monkeypatch.setenv(
        "PYCIRCUIT_LINKER", str(_native_helper(native, "pycircuit-link"))
    )
    source_final = built_design / "linked/design_top.ac"
    unmanaged = tmp_path / "unmanaged.ac"
    current_bytes = source_final.read_bytes()
    unmanaged.write_bytes(current_bytes)
    module = _materializer_module()

    from pycircuit._driver import _validate_published_program
    from pycircuit._publication import _publication_owner_program, _publish_file

    owner = _publication_owner_program(
        package="preview",
        path="design_top.py",
        definition='@"preview.design_top.DesignTop"',
    )
    original_read = module._read_stable_file_bytes
    injected = False

    def publish_after_snapshot_read(path: Path) -> bytes:
        nonlocal injected
        if path == unmanaged and not injected:
            injected = True

            def rewrite(stage: Path) -> None:
                stage.write_bytes(current_bytes)

            _publish_file(
                unmanaged,
                owner=owner,
                build=rewrite,
                validate=_validate_published_program,
                replace=True,
            )
            return b"stale unmanaged snapshot"
        return original_read(path)

    monkeypatch.setattr(module, "_read_stable_file_bytes", publish_after_snapshot_read)
    observed = module.final_snapshot(unmanaged)

    assert injected
    assert observed == current_bytes
    assert observed != b"stale unmanaged snapshot"


@pytest.mark.parametrize("symlink_cpp", [False, True])
def test_preview_refuses_unmanaged_existing_output_directories(
    built_design: Path, tmp_path: Path, symlink_cpp: bool
) -> None:
    native = _require_preview_tools()
    source_artifacts = built_design / "artifacts"
    output = tmp_path / "unmanaged-artifacts"
    output.mkdir()
    external_cpp = tmp_path / "copied-cpp"
    shutil.copytree(source_artifacts / "cpp", external_cpp)
    if symlink_cpp:
        try:
            (output / "cpp").symlink_to(external_cpp, target_is_directory=True)
        except (NotImplementedError, OSError):
            pytest.skip("directory symlinks are unavailable")
    else:
        shutil.copytree(source_artifacts / "cpp", output / "cpp")
    shutil.copytree(source_artifacts / "verilog", output / "verilog")
    before_cpp = _tree_bytes(external_cpp if symlink_cpp else output / "cpp")
    before_verilog = _tree_bytes(output / "verilog")
    final = built_design / "linked/design_top.ac"
    result = subprocess.run(
        [
            sys.executable,
            str(MATERIALIZER),
            str(final),
            str(output),
            str(_parts_helper(native)),
        ],
        text=True,
        capture_output=True,
        check=False,
        timeout=120,
        env=_materializer_env(native),
    )

    assert result.returncode != 0
    assert re.search(
        r"control|managed|publication|owner", result.stderr, re.I
    ), result.stderr
    assert _tree_bytes(external_cpp if symlink_cpp else output / "cpp") == before_cpp
    assert _tree_bytes(output / "verilog") == before_verilog
    assert not (output / ".cpp.pycircuit-publication").exists()
    assert not (output / ".verilog.pycircuit-publication").exists()
    if symlink_cpp:
        assert (output / "cpp").is_symlink()


def test_duplicate_report_name_in_one_source_instance_is_rejected_before_link_output(
    tmp_path: Path,
) -> None:
    native = _require_preview_tools()
    build = _configure_preview(
        tmp_path / "duplicate-report-source",
        native=native,
        design="duplicate_report_top",
    )
    result = subprocess.run(
        [
            "cmake",
            "--build",
            str(build),
            "--target",
            "preview-build",
            "--parallel",
            "4",
        ],
        text=True,
        capture_output=True,
        check=False,
        timeout=900,
    )

    assert result.returncode != 0
    assert re.search(r"duplicate|report|gauge", result.stdout + result.stderr, re.I)
    assert not (build / "linked/duplicate_report_top.ac").exists()
    assert not (build / "artifacts/cpp/generated.json").exists()
    assert not (build / "artifacts/verilog/generated.json").exists()


def test_fresh_final_duplicate_report_name_is_rejected_by_both_emitters_and_materializer(
    tmp_path: Path,
) -> None:
    native = _require_preview_tools()
    valid = _build_preview(
        tmp_path / "valid-report-probe",
        native=native,
        design="report_probe_top",
    )
    original_final = valid / "linked/report_probe_top.ac"
    mutated = tmp_path / "duplicate-report.final.ac"
    mutated.write_text(
        _duplicate_report_name(original_final.read_text(encoding="utf-8")),
        encoding="utf-8",
    )
    design_helper = _native_helper(native, "pycircuit-link")
    verify = subprocess.run(
        [
            str(design_helper),
            "--design",
            str(mutated),
            "--verify-only",
            "--require-final",
        ],
        text=True,
        capture_output=True,
        check=False,
        timeout=60,
    )
    assert verify.returncode != 0 and "report name must be unique" in verify.stderr

    for backend in ("cpp", "verilog"):
        output = tmp_path / f"duplicate-report-{backend}.out"
        emitted = subprocess.run(
            [
                sys.executable,
                "-m",
                "pycircuit.cli",
                "emit",
                str(mutated),
                "--target",
                backend,
                "-o",
                str(output),
            ],
            text=True,
            capture_output=True,
            check=False,
            timeout=60,
            env={
                **_materializer_env(native),
                "PYCIRCUIT_EMITTER": str(_parts_helper(native)),
            },
        )
        assert (
            emitted.returncode != 0 and "report name must be unique" in emitted.stderr
        )
        assert not output.exists()

    artifacts = valid / "artifacts"
    before = {target: _tree_bytes(artifacts / target) for target in ("cpp", "verilog")}
    rejected = _materialize_final(mutated, artifacts, native)
    assert rejected.returncode != 0
    assert re.search(r"duplicate|report|gauge", rejected.stderr, re.I)
    assert {target: _tree_bytes(artifacts / target) for target in before} == before


@pytest.mark.parametrize(
    ("design", "word"), [("value_probe_top", 7), ("wrapped_value_probe_top", 255)]
)
def test_same_final_emits_narrow_integer_and_bool_in_both_runners(
    tmp_path: Path, design: str, word: int
) -> None:
    build = _build_preview(
        tmp_path / design, native=_require_preview_tools(), design=design
    )
    final = build / f"linked/{design}.ac"
    digest = _sha256(final)
    traces = {}
    for backend in ("cpp", "verilog"):
        events = tmp_path / f"{backend}.jsonl"
        result = _run_model(
            build, backend, FIXTURE / "configs/three-ticks.json", events=events
        )
        assert result.returncode == 0, result.stderr
        traces[backend] = events.read_bytes()
        _oracle().assert_value_probe_run(traces[backend], word=word)
    _oracle().assert_repeated_run_identical(traces["cpp"], traces["verilog"])
    assert _sha256(final) == digest
