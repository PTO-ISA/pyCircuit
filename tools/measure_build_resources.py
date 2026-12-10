#!/usr/bin/env python3
"""Measure selected build reliability build phases, process-group RSS, and finite generated C++ runs.

All generated fixtures, build products, C++ drivers, logs, and reports are
written below the caller's disposable output directory. The RSS result is a
sampled sum of process RSS in an owned POSIX process group, not an exact or
exclusive-memory peak. The long-run rate includes drive and step calls to the generated DUT and is not a bare-kernel or steady-state guarantee.
"""

from __future__ import annotations

import argparse
import hashlib
import importlib.util
import json
import math
import os
import platform
import shutil
import subprocess
import sys
from datetime import datetime, timezone
from pathlib import Path
from typing import Any

from process_usage import run_sampled

REPO = Path(__file__).resolve().parents[1]
BUILD_MEASURER = REPO / "tools/measure_source_build.py"
GENERATOR = REPO / "benchmarks/source-units/generate.py"
PARALLEL_JOBS = 4
SELECTED_SIZES = {"shared": (1, 16), "distinct": (1, 8)}
SMALL_SIZES = {"shared": (1,), "distinct": (1,)}


def _load_module(path: Path, name: str):
    spec = importlib.util.spec_from_file_location(name, path)
    if spec is None or spec.loader is None:
        raise RuntimeError(f"cannot load Python module at {path}")
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def _json_write(path: Path, value: Any) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    temporary = path.with_suffix(path.suffix + ".tmp")
    temporary.write_text(
        json.dumps(value, indent=2, sort_keys=True) + "\n", encoding="utf-8"
    )
    temporary.replace(path)


def _sha256(path: Path) -> str:
    digest = hashlib.sha256()
    with path.open("rb") as stream:
        for block in iter(lambda: stream.read(1024 * 1024), b""):
            digest.update(block)
    return digest.hexdigest()


def _version(command: list[str], *, cwd: Path, env: dict[str, str]) -> str:
    result = subprocess.run(
        command, cwd=cwd, env=env, text=True, capture_output=True, check=False
    )
    if result.returncode:
        return f"unavailable (exit {result.returncode}): {result.stderr.strip()}"
    return (result.stdout or result.stderr).splitlines()[0]


def _configure_command(
    cmake: str, source: Path, build: Path, prefix: Path
) -> list[str]:
    return [
        cmake,
        "-S",
        str(source),
        "-B",
        str(build),
        "-G",
        "Ninja",
        f"-DPYCIRCUIT_PREFIX={prefix}",
        f"-DCMAKE_PREFIX_PATH={prefix}",
    ]


def _build_command(cmake: str, build: Path, target: str, jobs: int) -> list[str]:
    return [
        cmake,
        "--build",
        str(build),
        "--target",
        target,
        "--verbose",
        "--parallel",
        str(jobs),
    ]


def _phase(
    *,
    argv: list[str],
    cwd: Path,
    env: dict[str, str],
    logs: Path,
    label: str,
    sample_interval: float,
    timeout: float,
) -> dict[str, Any]:
    return run_sampled(
        argv,
        cwd=cwd,
        env=env,
        log_dir=logs,
        label=label,
        sample_interval_seconds=sample_interval,
        timeout_seconds=timeout,
    )


def _must_succeed(phase: dict[str, Any]) -> None:
    if phase["exit_status"] != 0 or phase["timed_out"]:
        stderr_path = Path(phase["stderr_log"])
        stdout_path = Path(phase["stdout_log"])
        stderr = stderr_path.read_text(encoding="utf-8", errors="replace")[-8000:]
        stdout = stdout_path.read_text(encoding="utf-8", errors="replace")[-4000:]
        raise RuntimeError(
            f"stage failed or timed out: argv={phase['argv']!r}, "
            f"exit={phase['exit_status']}, timeout={phase['timed_out']}\n"
            f"stdout tail:\n{stdout}\nstderr tail:\n{stderr}"
        )


def _executed_commands(stdout_path: Path, build_measurer) -> list[dict[str, Any]]:
    return build_measurer._executed_commands(
        stdout_path.read_text(encoding="utf-8", errors="replace")
    )


def _phase_record(name: str, phase: dict[str, Any], build_measurer) -> dict[str, Any]:
    commands = _executed_commands(Path(phase["stdout_log"]), build_measurer)
    return {
        "name": name,
        "argv": phase["argv"],
        "cwd": phase["cwd"],
        "exit_status": phase["exit_status"],
        "timed_out": phase["timed_out"],
        "timeout_cleanup": phase["timeout_cleanup"],
        "wall_seconds": phase["wall_seconds"],
        "rss": phase["rss"],
        "process_group": phase["process_group"],
        "stdout_log": phase["stdout_log"],
        "stderr_log": phase["stderr_log"],
        "executed_commands": commands,
    }


def _validate_source_units(build: Path, stems: list[str]) -> dict[str, Any]:
    rows = []
    for stem in stems:
        unit = build / "units" / stem
        body = unit / f"{stem}.acir"
        interface = unit / f"{stem}.interface.acir"
        receipt = unit / "unit.json"
        if not all(path.is_file() for path in (body, interface, receipt)):
            raise RuntimeError(f"incomplete per-source unit for {stem}: {unit}")
        receipt_json = json.loads(receipt.read_text(encoding="utf-8"))
        if receipt_json.get("source", {}).get("path") != f"{stem}.py":
            raise RuntimeError(
                f"unit receipt source mismatch for {stem}: {receipt_json}"
            )
        rows.append(
            {
                "source": f"src/{stem}.py",
                "body": str(body),
                "interface": str(interface),
                "receipt": str(receipt),
                "definition_count": 1,
            }
        )
    outputs = sorted((build / "units").glob("*/*.acir"))
    expected_count = len(stems) * 2
    if len(outputs) != expected_count:
        raise RuntimeError(
            f"per-source ACIR inventory mismatch: expected {expected_count} ACIR files, got {len(outputs)}"
        )
    final = build / "design_top.ac"
    if not final.is_file():
        raise RuntimeError(f"linked final artifact missing: {final}")
    return {"source_units": rows, "linked_final": str(final)}


def _validate_backend_inventory(
    build: Path, stems: list[str], build_measurer
) -> dict[str, Any]:
    inventory: dict[str, Any] = {}
    expected_owners = {("measurement", f"{stem}.py") for stem in stems}
    executable_count = len(stems)
    for target in ("cpp", "verilog"):
        root = build / target
        receipt_path = root / "generated.json"
        if not receipt_path.is_file():
            raise RuntimeError(f"missing {target} generated.json: {receipt_path}")
        receipt = json.loads(receipt_path.read_text(encoding="utf-8"))
        groups = receipt.get("source_groups")
        if not isinstance(groups, list):
            raise RuntimeError(f"{target} receipt has no source_groups list")
        receipt_files = receipt.get("files")
        if not isinstance(receipt_files, list):
            raise RuntimeError(f"{target} receipt has no top-level files list")
        generated_root = root.resolve(strict=True)
        top_roles: dict[str, str] = {}
        resolved_top_files: dict[str, str] = {}

        def validate_file(
            relative: object,
            context: str,
            *,
            root: Path = root,
            generated_root: Path = generated_root,
            target: str = target,
        ) -> str:
            if (
                not isinstance(relative, str)
                or not relative
                or "\\" in relative
                or Path(relative).is_absolute()
                or ".." in Path(relative).parts
            ):
                raise RuntimeError(
                    f"{target} has unsafe receipt file path for {context}: {relative!r}"
                )
            candidate = root / relative
            try:
                resolved = candidate.resolve(strict=True)
            except OSError as exc:
                raise RuntimeError(
                    f"{target} receipt-declared file is missing: {relative}"
                ) from exc
            if not resolved.is_relative_to(generated_root):
                raise RuntimeError(
                    f"{target} receipt file escapes output root: {relative}"
                )
            if candidate.is_symlink() or not candidate.is_file():
                raise RuntimeError(
                    f"{target} receipt file is not a regular file: {relative}"
                )
            return str(resolved)

        for item in receipt_files:
            if not isinstance(item, dict):
                raise RuntimeError(
                    f"{target} top-level file row is malformed: {item!r}"
                )
            relative, role = item.get("path"), item.get("role")
            if not isinstance(role, str) or not role:
                raise RuntimeError(f"{target} receipt file has invalid role: {item!r}")
            resolved = validate_file(relative, "top-level receipt")
            if relative in top_roles:
                raise RuntimeError(
                    f"{target} top-level receipt path is duplicated: {relative}"
                )
            resolved_top_files[relative] = resolved
            top_roles[relative] = role

        required_top_roles = {"CMakeLists.txt": "cmake", "ports.json": "runtime-glue"}
        if target == "cpp":
            required_top_roles.update(
                {
                    "pycircuit_support.hpp": "runtime-glue",
                    "pycircuit_system.hpp": "runtime-glue",
                }
            )
        else:
            required_top_roles["design_top.sv"] = "rtl"
        for relative, role in required_top_roles.items():
            if top_roles.get(relative) != role:
                raise RuntimeError(
                    f"{target} required receipt file {relative} has role/path record {top_roles.get(relative)!r}; expected role {role!r}"
                )
        owners = set()
        seen_files: set[str] = set()
        source_group_paths = []
        for row in groups:
            source = row.get("source")
            if not isinstance(source, dict):
                raise RuntimeError(f"{target} group has malformed source owner: {row}")
            package = source.get("package")
            source_path = source.get("path")
            if not isinstance(package, str) or not isinstance(source_path, str):
                raise RuntimeError(f"{target} group has malformed source owner: {row}")
            owner = (package, source_path)
            if owner in owners:
                raise RuntimeError(f"{target} source owner is duplicated: {owner}")
            owners.add(owner)
            files = row.get("files")
            if not isinstance(files, list) or not files:
                raise RuntimeError(
                    f"{target} source group has no declared files: {owner}"
                )
            resolved_files = []
            for relative in files:
                resolved = validate_file(relative, f"source group {owner}")
                if relative in seen_files:
                    raise RuntimeError(
                        f"{target} generated file path is duplicated across groups: {relative}"
                    )
                if relative not in top_roles:
                    raise RuntimeError(
                        f"{target} source-group file is absent from top-level receipt.files: {relative}"
                    )
                seen_files.add(relative)
                resolved_files.append((relative, resolved))
            source_group_paths.append((row, owner, resolved_files))
        if owners != expected_owners:
            raise RuntimeError(
                f"{target} owner inventory mismatch: expected {expected_owners}, got {owners}"
            )
        if len(groups) != len(expected_owners):
            raise RuntimeError(
                f"{target} source group count/uniqueness mismatch: expected {len(expected_owners)}, got {len(groups)}"
            )
        implementation_extension = ".cpp" if target == "cpp" else ".v"
        normalized = []
        implementation_files = 0
        for group, owner, resolved_files in source_group_paths:
            files = group["files"]
            stem = Path(owner[1]).stem
            implementation = f"sources/measurement/{stem}{implementation_extension}"
            expected_stem = {
                f"sources/measurement/{stem}.source-map.json": "source-map",
                implementation: "source" if target == "cpp" else "rtl",
            }
            if target == "cpp":
                expected_stem[f"sources/measurement/{stem}.hpp"] = "header"
            observed_files = set(files)
            expected_group_files = set(expected_stem)
            if observed_files != expected_group_files:
                raise RuntimeError(
                    f"{target} source group {owner} has files {sorted(observed_files)}; expected {sorted(expected_group_files)}"
                )
            for relative, expected_role in expected_stem.items():
                if top_roles.get(relative) != expected_role:
                    raise RuntimeError(
                        f"{target} source group {owner} file {relative} has receipt role {top_roles.get(relative)!r}; expected {expected_role!r}"
                    )
            implementations = [
                path for path in files if path.endswith(implementation_extension)
            ]
            if implementations != [implementation]:
                raise RuntimeError(
                    f"{target} source group {owner} has implementation files {implementations}; expected {[implementation]}"
                )
            implementation_files += len(implementations)
            normalized.append(
                {
                    "source": group["source"],
                    "files": files,
                    "resolved_files": [
                        {"path": path, "resolved_path": resolved}
                        for path, resolved in resolved_files
                    ],
                    "implementation_files": implementations,
                }
            )
        if implementation_files != executable_count:
            raise RuntimeError(
                f"{target} implementation group count mismatch: expected {executable_count}, got {implementation_files}"
            )
        inventory[target] = {
            "groups": normalized,
            "receipt_files": [
                {
                    "path": relative,
                    "role": top_roles[relative],
                    "resolved_path": resolved_top_files[relative],
                }
                for relative in top_roles
            ],
            "implementation_file_count": implementation_files,
            "definition_count": executable_count,
        }
    return inventory


def _write_cpp_driver(project: Path, generated: Path, instances: int) -> None:
    ports = json.loads((generated / "ports.json").read_text(encoding="utf-8"))
    domains = ports["domains"]
    inputs = ports["inputs"]
    if len(inputs) != 2 or [domains["clock"], domains["reset"]] != [0, 1]:
        raise RuntimeError("expected a portless measured module with clock and reset")
    if any(port["width"] != 1 for port in inputs):
        raise RuntimeError("clock and reset must be one-bit inputs")
    outputs = ports["outputs"]
    if len(outputs) != 1 or outputs[0]["availability"] is not None:
        raise RuntimeError("expected one unconditionally available measurement result")
    output = outputs[0]
    fields = {tuple(field["path"]): field for field in output["fields"]}
    if len(fields) != instances or output["width"] != instances * 8:
        raise RuntimeError("measurement result width does not match the instance count")
    ordered_fields = [fields[(f"out_{index}",)] for index in range(instances)]
    if any(field["width"] != 8 for field in ordered_fields):
        raise RuntimeError("measurement result fields must be eight bits")
    output_wire = output["wire"]
    if not isinstance(output_wire, str) or not output_wire.isidentifier():
        raise RuntimeError("measurement result has an invalid C++ wire name")

    (project / "CMakeLists.txt").write_text(
        """cmake_minimum_required(VERSION 3.25)
project(PycircuitResourceDriver LANGUAGES CXX)
add_subdirectory("${PYC_RESOURCE_CPP_DIR}" generated)
add_executable(pycircuit_system measure.cpp)
target_compile_features(pycircuit_system PRIVATE cxx_std_20)
target_link_libraries(pycircuit_system PRIVATE pycircuit_modules)
""",
        encoding="utf-8",
    )
    source = r"""#include "pycircuit_system.hpp"
#include <array>
#include <charconv>
#include <chrono>
#include <cstdint>
#include <iostream>
#include <limits>
#include <stdexcept>
#include <string_view>
#include <vector>

namespace {
using Clock = std::chrono::steady_clock;
using Flags = gfsim::wire<gfsim::Bits<1>>;
constexpr std::array<unsigned, INSTANCE_COUNT> offsets{FIELD_OFFSETS};
using Sample = std::array<unsigned, offsets.size()>;

Sample sample(const pyc_dut &dut) {
  const auto packed = dut.sample().RESULT_WIRE.packed();
  if (!packed.isFullyKnown())
    throw std::runtime_error("measurement output is not fully known");
  Sample result{};
  for (std::size_t index = 0; index < offsets.size(); ++index)
    for (unsigned bit = 0; bit < 8; ++bit)
      result[index] |= unsigned(packed.value().bit(offsets[index] + bit)) << bit;
  return result;
}

struct Run {
  std::uint64_t nanoseconds;
  Sample first;
  Sample last;
  std::vector<Sample> trace;
};

Run execute(pyc_dut &dut, std::uint64_t epochs, bool trace) {
  auto &system = dut.system();
  Run result{};
  const auto start = Clock::now();
  for (std::uint64_t epoch = 0; epoch < epochs; ++epoch) {
    for (unsigned level : {0u, 1u}) {
      dut.drive({Flags::known(gfsim::Bits<1>{level}),
                 Flags::known(gfsim::Bits<1>{0})});
      if (system.Step() != gfsim::SimStepResult::Running)
        throw std::runtime_error("simulation failed to take a sample step");
    }
    if (trace || epoch == 0 || epoch + 1 == epochs) {
      const Sample value = sample(dut);
      if (epoch == 0) result.first = value;
      if (epoch + 1 == epochs) result.last = value;
      if (trace) result.trace.push_back(value);
    }
  }
  result.nanoseconds =
      std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - start)
          .count();
  if (system.cycle() != 2 * epochs || !system.failureInfo().code.empty())
    throw std::runtime_error("incorrect sample step count or failure status");
  return result;
}

void writeSample(const Sample &sample) {
  std::cout << '[';
  for (std::size_t index = 0; index < sample.size(); ++index) {
    if (index) std::cout << ',';
    std::cout << sample[index];
  }
  std::cout << ']';
}

void writeTrace(const std::vector<Sample> &trace) {
  std::cout << '[';
  for (std::size_t index = 0; index < trace.size(); ++index) {
    if (index) std::cout << ',';
    writeSample(trace[index]);
  }
  std::cout << ']';
}
} // namespace

int main(int argc, char **argv) {
  const bool trace = argc == 3 && std::string_view(argv[2]) == "--trace";
  if (argc != 2 && !trace) return 2;
  const std::string_view input(argv[1]);
  std::uint64_t epochs = 0;
  const auto parsed = std::from_chars(input.data(), input.data() + input.size(), epochs);
  if (parsed.ec != std::errc{} || parsed.ptr != input.data() + input.size() ||
      epochs == 0 || epochs > std::numeric_limits<std::uint64_t>::max() / 2 ||
      (trace && epochs != 3))
    return 2;

  try {
    const auto start = Clock::now();
    pyc_dut dut;
    auto &system = dut.system();
    const auto low = Flags::known(gfsim::Bits<1>{0});
    dut.drive({low, low});
    system.Build();
    system.Reset();
    if (system.state() != gfsim::SimSystemState::Ready || system.cycle() != 0)
      throw std::runtime_error("initial Build/Reset failed");
    const auto setup =
        std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - start)
            .count();
    const auto first = execute(dut, epochs, trace);
    dut.drive({low, low});
    system.Reset();
    if (system.state() != gfsim::SimSystemState::Ready || system.cycle() != 0)
      throw std::runtime_error("same-model Reset failed");
    const auto replay = execute(dut, epochs, trace);

    std::cout << "{\"epochs\":" << epochs
              << ",\"sample_steps\":" << system.cycle()
              << ",\"setup_ns\":" << setup
              << ",\"step_loop_ns\":" << first.nanoseconds
              << ",\"reset_replay_ns\":" << replay.nanoseconds
              << ",\"failure_info_empty\":true,\"first_sample\":";
    writeSample(first.first);
    std::cout << ",\"last_sample\":";
    writeSample(first.last);
    std::cout << ",\"replay_first_sample\":";
    writeSample(replay.first);
    std::cout << ",\"replay_last_sample\":";
    writeSample(replay.last);
    if (trace) {
      std::cout << ",\"trace\":";
      writeTrace(first.trace);
      std::cout << ",\"replay_trace\":";
      writeTrace(replay.trace);
    }
    std::cout << "}\n";
  } catch (const std::exception &error) {
    std::cerr << error.what() << '\n';
    return 1;
  }
}
"""
    source = (
        source.replace("INSTANCE_COUNT", str(instances))
        .replace(
            "FIELD_OFFSETS", ", ".join(str(field["low"]) for field in ordered_fields)
        )
        .replace("RESULT_WIRE", output_wire)
    )
    (project / "measure.cpp").write_text(source, encoding="utf-8")


def _validate_cpp_run(
    phase: dict[str, Any], epochs: int, instances: int, *, trace: bool = False
) -> dict[str, Any]:
    stdout = Path(phase["stdout_log"]).read_text(encoding="utf-8")
    row = json.loads(stdout)
    initial = [0] * instances
    driven = [index % 251 + 1 for index in range(instances)]
    last = initial if epochs == 1 else driven
    if (
        row.get("epochs") != epochs
        or row.get("sample_steps") != 2 * epochs
        or row.get("failure_info_empty") is not True
        or row.get("first_sample") != initial
        or row.get("last_sample") != last
        or row.get("replay_first_sample") != initial
        or row.get("replay_last_sample") != last
    ):
        raise RuntimeError(f"finite C++ run or same-model reset replay mismatch: {row}")
    if trace and any(
        row.get(key) != [initial, driven, driven] for key in ("trace", "replay_trace")
    ):
        raise RuntimeError(f"three-clock C++ sample oracle mismatch: {row}")
    return row


def _run_long_measurements(
    *,
    executable: Path,
    case: dict[str, Any],
    case_root: Path,
    epochs: list[int],
    repeats: int,
    env: dict[str, str],
    sample_interval: float,
    timeout: float,
    report: dict[str, Any],
) -> None:
    measurements = []
    for epoch_count in epochs:
        epoch_rows = []
        for repeat in range(1, repeats + 1):
            label = f"cpp-{epoch_count}-repeat-{repeat}"
            phase = _phase(
                argv=[
                    str(executable),
                    str(epoch_count),
                ],
                cwd=case_root,
                env=env,
                logs=case_root / "logs",
                label=label,
                sample_interval=sample_interval,
                timeout=timeout,
            )
            if phase["exit_status"] != 0 or phase["timed_out"]:
                report["long_runs"] = report.get("long_runs", []) + [
                    {
                        "case": case,
                        "measurements": [
                            {
                                "epochs": epoch_count,
                                "runs": [
                                    {
                                        "repeat": repeat,
                                        "argv": phase["argv"],
                                        "exit_status": phase["exit_status"],
                                        "timed_out": phase["timed_out"],
                                        "wall_seconds": phase["wall_seconds"],
                                        "timeout_cleanup": phase["timeout_cleanup"],
                                        "process_rss": phase["rss"],
                                        "stdout_log": phase["stdout_log"],
                                        "stderr_log": phase["stderr_log"],
                                    }
                                ],
                            }
                        ],
                    }
                ]
                _json_write(case_root.parent / "report.json", report)
            _must_succeed(phase)
            row = _validate_cpp_run(phase, epoch_count, case["instances"])
            step_seconds = row["step_loop_ns"] / 1_000_000_000
            replay_seconds = row["reset_replay_ns"] / 1_000_000_000
            epoch_rows.append(
                {
                    **row,
                    "repeat": repeat,
                    "process_wall_seconds_including_startup": phase["wall_seconds"],
                    "process_rss": phase["rss"],
                    "step_epochs_per_second": (
                        epoch_count / step_seconds if step_seconds else None
                    ),
                    "reset_replay_epochs_per_second": (
                        epoch_count / replay_seconds if replay_seconds else None
                    ),
                    "amortized_epochs_per_second_including_process_startup": (
                        (epoch_count * 2) / phase["wall_seconds"]
                        if phase["wall_seconds"]
                        else None
                    ),
                    "timing_note": (
                        "step-loop rate includes clock drives, executor work, and sampled output checks; "
                        "process rate includes startup and both measured runs; "
                        "neither is bare-kernel or steady-state throughput"
                    ),
                    "argv": phase["argv"],
                    "exit_status": phase["exit_status"],
                    "wall_seconds": phase["wall_seconds"],
                    "timeout_cleanup": phase["timeout_cleanup"],
                    "stdout_log": phase["stdout_log"],
                    "stderr_log": phase["stderr_log"],
                }
            )
        measurements.append({"epochs": epoch_count, "runs": epoch_rows})
        report["long_runs"] = report.get("long_runs", []) + [
            {
                "case": case,
                "measurements": [measurements[-1]],
            }
        ]
        _json_write(case_root.parent / "report.json", report)


def _measure_case(
    *,
    axis: str,
    size: int,
    output: Path,
    prefix: Path,
    cmake: str,
    env: dict[str, str],
    sample_interval: float,
    timeout: float,
    build_jobs: int,
    epochs: list[int],
    repeats: int,
    build_measurer,
    report: dict[str, Any],
) -> dict[str, Any]:
    generator = _load_module(GENERATOR, "measurement_resource_generator")
    case_root = output / f"{axis}-{size}"
    fixture = generator.generate_case(case_root / "fixture", axis, size)
    logs = case_root / "logs"
    build = case_root / "build"
    current_case = {
        "axis": axis,
        "size": size,
        "source_units": fixture["source_units"],
        "definitions": fixture["definitions"],
        "instances": fixture["instances"],
    }
    case_report = {
        "case": current_case,
        "phases": [],
        "source_inventory": None,
        "backend_inventory": None,
        "three_cycle_sample_oracle": None,
    }
    report["cases"].append(case_report)
    phases = case_report["phases"]

    def record_phase(name: str, phase: dict[str, Any]) -> dict[str, Any]:
        row = _phase_record(name, phase, build_measurer)
        phases.append(row)
        _json_write(output / "report.json", report)
        _must_succeed(phase)
        return row

    configure = _phase(
        argv=_configure_command(cmake, case_root / "fixture", build, prefix),
        cwd=case_root / "fixture",
        env=env,
        logs=logs,
        label="configure-source-graph",
        sample_interval=sample_interval,
        timeout=timeout,
    )
    record_phase("configure_source_graph", configure)

    source_build = _phase(
        argv=_build_command(cmake, build, "source-unit-all", build_jobs),
        cwd=case_root / "fixture",
        env=env,
        logs=logs,
        label="source-compile-link",
        sample_interval=sample_interval,
        timeout=timeout,
    )
    record_phase("source_compile_link", source_build)
    source_inventory = _validate_source_units(build, fixture["stems"])
    case_report["source_inventory"] = source_inventory
    _json_write(output / "report.json", report)
    compile_commands = phases[-1]["executed_commands"]
    compile_sources = {
        Path(row["source"]).name
        for row in compile_commands
        if row.get("kind") == "pycircuit_compile" and row.get("source")
    }
    if compile_sources != {f"{stem}.py" for stem in fixture["stems"]}:
        raise RuntimeError(
            f"per-source compile command inventory mismatch: expected {fixture['stems']}, got {compile_sources}"
        )
    if not any(row.get("kind") == "pycircuit_link" for row in compile_commands):
        raise RuntimeError(
            "verbose source build did not show an explicit pycircuit link"
        )

    emit_phases = {}
    for target in ("cpp", "verilog"):
        emitted = _phase(
            argv=_build_command(cmake, build, f"emit_{target}", build_jobs),
            cwd=case_root / "fixture",
            env=env,
            logs=logs,
            label=f"emit-{target}",
            sample_interval=sample_interval,
            timeout=timeout,
        )
        emit_record = record_phase(f"emit_{target}", emitted)
        if not any(
            row.get("kind") == f"pycircuit_emit_{target}"
            for row in emit_record["executed_commands"]
        ):
            raise RuntimeError(
                f"verbose emit_{target} build has no public emit command"
            )
        emit_phases[target] = phases[-1]
    backend_inventory = _validate_backend_inventory(
        build, fixture["stems"], build_measurer
    )
    case_report["backend_inventory"] = backend_inventory
    _json_write(output / "report.json", report)

    cpp_source = build / "cpp"
    model_source = case_root / "model-project"
    model_source.mkdir()
    _write_cpp_driver(model_source, cpp_source, fixture["instances"])

    model_build = case_root / "model-build"
    configured = _phase(
        argv=[
            *_configure_command(cmake, model_source, model_build, prefix),
            f"-DPYC_RESOURCE_CPP_DIR={cpp_source}",
        ],
        cwd=model_source,
        env=env,
        logs=logs,
        label="configure-model-cmake",
        sample_interval=sample_interval,
        timeout=timeout,
    )
    record_phase("configure_generated_cpp_model", configured)

    model_compile = _phase(
        argv=_build_command(cmake, model_build, "pycircuit_modules", build_jobs),
        cwd=model_source,
        env=env,
        logs=logs,
        label="build-model-cmake-tus",
        sample_interval=sample_interval,
        timeout=timeout,
    )
    model_record = record_phase("build_cpp_model_translation_units", model_compile)
    expected_tus = {
        str((cpp_source / path).resolve())
        for group in backend_inventory["cpp"]["groups"]
        for path in group["implementation_files"]
    }
    observed_tus = {
        str(Path(row["source"]).resolve())
        for row in model_record["executed_commands"]
        if row.get("source") and row["kind"].startswith("cpp_")
    }
    if observed_tus != expected_tus:
        raise RuntimeError(
            f"generated C++ source TU compile inventory mismatch: expected {expected_tus}, got {observed_tus}"
        )

    driver_compile = _phase(
        argv=_build_command(cmake, model_build, "pycircuit_system", build_jobs),
        cwd=model_source,
        env=env,
        logs=logs,
        label="build-standalone-cpp-driver",
        sample_interval=sample_interval,
        timeout=timeout,
    )
    driver_record = record_phase("compile_standalone_cpp_driver", driver_compile)
    kinds = {row["kind"] for row in driver_record["executed_commands"]}
    if not {"cpp_system_target_compile", "cpp_system_link"} <= kinds:
        raise RuntimeError("standalone C++ driver did not compile and link")

    runner = model_build / (
        "pycircuit_system.exe" if os.name == "nt" else "pycircuit_system"
    )
    if not runner.is_file():
        raise RuntimeError(f"generated C++ runner missing: {runner}")
    small_run = _phase(
        argv=[str(runner), "3", "--trace"],
        cwd=case_root,
        env=env,
        logs=logs,
        label="three-cycle-runner-oracle",
        sample_interval=sample_interval,
        timeout=180,
    )
    record_phase("three_cycle_cpp_runner", small_run)
    oracle = _validate_cpp_run(small_run, 3, fixture["instances"], trace=True)
    case_report["three_cycle_sample_oracle"] = oracle
    _json_write(output / "report.json", report)

    _run_long_measurements(
        executable=runner,
        case=current_case,
        case_root=case_root,
        epochs=epochs,
        repeats=repeats,
        env=env,
        sample_interval=sample_interval,
        timeout=timeout,
        report=report,
    )
    return case_report


def _parse_epochs(values: list[str]) -> list[int]:
    epochs = []
    for value in values:
        try:
            parsed = int(value)
        except ValueError as exc:
            raise argparse.ArgumentTypeError(f"invalid epoch count: {value}") from exc
        if parsed <= 0 or parsed > ((1 << 64) - 1) // 2:
            raise argparse.ArgumentTypeError("epoch counts must be in 1..UINT64_MAX/2")
        epochs.append(parsed)
    if epochs != sorted(set(epochs)):
        raise argparse.ArgumentTypeError("epoch counts must be unique and increasing")
    return epochs


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument(
        "--prefix", type=Path, required=True, help="fresh installed pycircuit prefix"
    )
    parser.add_argument(
        "--output-dir",
        type=Path,
        required=True,
        help="empty disposable output directory",
    )
    parser.add_argument(
        "--sizes", choices=("small", "selected", "all"), default="selected"
    )
    parser.add_argument("--epochs", nargs="+", default=["1000", "10000", "100000"])
    parser.add_argument("--repeats", type=int, default=2)
    parser.add_argument("--rss-interval", type=float, default=0.05)
    parser.add_argument("--timeout", type=float, default=7200)
    parser.add_argument("--build-jobs", type=int, default=PARALLEL_JOBS)
    arguments = parser.parse_args()
    try:
        epochs = _parse_epochs(arguments.epochs)
    except argparse.ArgumentTypeError as exc:
        parser.error(str(exc))
    if arguments.repeats <= 0 or arguments.build_jobs <= 0:
        parser.error("--repeats and --build-jobs must be positive")
    if (
        not math.isfinite(arguments.rss_interval)
        or arguments.rss_interval <= 0
        or not math.isfinite(arguments.timeout)
        or arguments.timeout <= 0
    ):
        parser.error("--rss-interval and --timeout must be finite and positive")

    prefix = arguments.prefix.resolve()
    output = arguments.output_dir.resolve()
    cli = prefix / "bin/pycircuit"
    config = prefix / "share/pycircuit/cmake/pycircuitConfig.cmake"
    metadata_path = prefix / "share/pycircuit/toolchain-metadata.json"
    for required in (cli, config, metadata_path):
        if not required.is_file():
            parser.error(f"fresh installed prefix input missing: {required}")
    if output.exists() and any(output.iterdir()):
        parser.error(f"output directory must be empty or absent: {output}")
    cmake = shutil.which("cmake")
    ninja = shutil.which("ninja")
    compiler = shutil.which("c++") or shutil.which("clang++") or shutil.which("g++")
    if not cmake or not ninja or not compiler:
        parser.error("cmake, ninja, and a C++ compiler must be available on PATH")

    output.mkdir(parents=True, exist_ok=True)
    env = dict(os.environ)
    env["CMAKE_PREFIX_PATH"] = str(prefix)
    env["PATH"] = str(prefix / "bin") + os.pathsep + env.get("PATH", "")
    head_result = subprocess.run(
        ["git", "rev-parse", "HEAD"],
        cwd=REPO,
        text=True,
        capture_output=True,
        check=True,
    )
    head = head_result.stdout.strip()
    metadata = json.loads(metadata_path.read_text(encoding="utf-8"))
    if metadata.get("git_sha") != head:
        parser.error(
            f"installed prefix git SHA {metadata.get('git_sha')} differs from checkout HEAD {head}"
        )
    status = subprocess.run(
        ["git", "status", "--short"],
        cwd=REPO,
        text=True,
        capture_output=True,
        check=True,
    ).stdout.splitlines()
    git_ref = subprocess.run(
        ["git", "rev-parse", "--abbrev-ref", "HEAD"],
        cwd=REPO,
        text=True,
        capture_output=True,
        check=True,
    ).stdout.strip()
    build_measurer = _load_module(
        BUILD_MEASURER, "measurement_existing_build_measurement"
    )
    toolchain_metadata_hash = _sha256(metadata_path)
    measurement_inputs = [
        REPO / "tools/process_usage.py",
        REPO / "tools/measure_build_resources.py",
        REPO / "tests/unit/test_process_usage.py",
        REPO / "tests/system/test_resource_runtime.py",
        GENERATOR,
        BUILD_MEASURER,
        metadata_path,
    ]
    missing_inputs = [str(path) for path in measurement_inputs if not path.is_file()]
    if missing_inputs:
        parser.error(f"developer measurement inputs are missing: {missing_inputs}")
    sizes = (
        SMALL_SIZES
        if arguments.sizes == "small"
        else SELECTED_SIZES if arguments.sizes == "selected" else build_measurer.SIZES
    )
    report: dict[str, Any] = {
        "status": "running",
        "metadata": {
            "created_utc": datetime.now(timezone.utc).isoformat(),
            "repository": str(REPO),
            "head": head,
            "git_ref": git_ref,
            "working_tree_status": status,
            "working_tree_changes_are_external_to_ir_identity": True,
            "developer_measurement_inputs": [
                {
                    "path": (
                        str(path.relative_to(REPO))
                        if path.is_relative_to(REPO)
                        else str(path)
                    ),
                    "sha256": _sha256(path),
                    "scope": "external developer measurement/gate provenance only; never IR identity or generated naming",
                }
                for path in measurement_inputs
            ],
            "prefix": str(prefix),
            "toolchain_metadata": metadata,
            "installed_toolchain_metadata_sha256": toolchain_metadata_hash,
            "report_checksum_scope": (
                "report.developer.sha256 binds these report.json bytes for external gate evidence only; it is not IR identity, a generated name, or a public protocol"
            ),
            "platform": platform.platform(),
            "python": sys.version,
            "cmake": _version([cmake, "--version"], cwd=REPO, env=env),
            "ninja": _version([ninja, "--version"], cwd=REPO, env=env),
            "cxx_compiler": _version([compiler, "--version"], cwd=REPO, env=env),
            "cli": str(cli),
            "logical_cpu_count": os.cpu_count(),
            "build_jobs": arguments.build_jobs,
            "sizes_selection": arguments.sizes,
            "selected_sizes": {axis: list(values) for axis, values in sizes.items()},
            "epochs": epochs,
            "repeats": arguments.repeats,
            "rss_sampling_interval_seconds": arguments.rss_interval,
            "rss_definition": (
                "At each ps sample, sum RSS of observed processes whose process group matches the isolated stage PGID; "
                "peak is max sampled sum in KiB. This is a sampled lower bound, not exact or exclusive memory."
            ),
            "rss_limits": [
                "short-lived children may start and exit between samples",
                "shared pages can be counted for more than one process",
                "detached/new-session processes outside the owned process group are excluded",
                "non-POSIX platforms and missing ps report RSS unavailable with a reason",
            ],
            "timing_definition": (
                "phase wall time includes the complete process invocation, startup, and ps sampler overhead; C++ step-loop timing includes clock drives and the sampled output checks; process wall also includes startup and reset replay"
            ),
            "throughput_boundary": (
                "finite epochs/s includes the C++ port driver and executor/runtime work; not a bare kernel, public promise, or steady-state guarantee"
            ),
        },
        "cases": [],
        "long_runs": [],
        "not_measured": [
            "exact physical/exclusive process-tree peak memory",
            "bare-kernel or steady-state throughput",
            "performance thresholds or regression guarantees",
            "sizes omitted by the selected --sizes mode",
        ],
    }
    _json_write(output / "report.json", report)
    try:
        for axis, case_sizes in sizes.items():
            for size in case_sizes:
                case_root = output / f"{axis}-{size}"
                case_root.mkdir(parents=True, exist_ok=False)
                _measure_case(
                    axis=axis,
                    size=size,
                    output=output,
                    prefix=prefix,
                    cmake=cmake,
                    env=env,
                    sample_interval=arguments.rss_interval,
                    timeout=arguments.timeout,
                    build_jobs=arguments.build_jobs,
                    epochs=epochs,
                    repeats=arguments.repeats,
                    build_measurer=build_measurer,
                    report=report,
                )
        report["status"] = "complete"
        _json_write(output / "report.json", report)
        digest = _sha256(output / "report.json")
        (output / "report.developer.sha256").write_text(
            f"{digest}  report.json\n", encoding="utf-8"
        )
        print(
            f"resource report: {output / 'report.json'}\nSHA-256: {digest}",
            flush=True,
        )
        return 0
    except Exception as exc:
        report["failure"] = {"message": str(exc), "type": type(exc).__name__}
        report["status"] = "failed"
        _json_write(output / "report.json", report)
        print(f"resource measurement failed: {exc}", file=sys.stderr, flush=True)
        return 1


if __name__ == "__main__":
    raise SystemExit(main())
