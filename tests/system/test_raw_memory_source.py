"""Directly wired Memory from source units through saved GFIR and generated hardware."""

from __future__ import annotations

import json
import os
import re
import shutil
from pathlib import Path

import pytest
from pycircuit._native_verify import native_helper
from raw_memory_oracle import protocol_rows, rows
from test_source_system_execution import _cli, _install, _ok, _run

pytestmark = pytest.mark.system
FIXTURES = Path(__file__).parent / "fixtures/raw_memory"
PACKAGE = "memory_suite"

KERNELS = [
    ("Sync", 1, 13, 2, 3, None),
    ("Dual", 2, 13, 2, 3, None),
    ("Byte", 0, 16, 3, 5, None),
    ("Sync32", 1, 32, 2, 4, "read-during-write"),
    ("Sync32", 1, 32, 2, 4, "initialized-zero"),
]
PROTOCOLS = [
    "ControllerL1",
    "ControllerL3",
    "ControllerL3Buffered",
    "MemoryBusy",
    "MemoryPipeline",
    "SharedControllerL1",
    "MemorySimple",
]


@pytest.fixture(scope="module")
def design_unit(tmp_path_factory: pytest.TempPathFactory) -> Path:
    unit = tmp_path_factory.mktemp("raw-memory-design") / "design"
    _ok(_compile(FIXTURES / "design.py", unit))
    return unit


@pytest.fixture(scope="module")
def protocol_unit(tmp_path_factory: pytest.TempPathFactory) -> Path:
    unit = tmp_path_factory.mktemp("raw-memory-protocol") / "protocol"
    _ok(_compile(FIXTURES / "protocol.py", unit))
    return unit


def _compile(source: Path, output: Path, *, providers=(), replace=False):
    return _cli(
        "compile",
        "--ir",
        "sac",
        "-c",
        str(source),
        "--source-root",
        str(source.parent),
        "--package-prefix",
        PACKAGE,
        "-o",
        str(output),
        *(item for provider in providers for item in ("-I", str(provider))),
        *(["--replace"] if replace else []),
    )


def _link(units: tuple[Path, ...], top: str, graph: Path):
    return _cli(
        "link",
        "--ir",
        "structured",
        "--target",
        "gfir",
        *(str(unit) for unit in units),
        "--top",
        f"{PACKAGE}.{top}",
        "-o",
        str(graph),
    )


def _refine(graph: Path, final: Path):
    return _cli(
        "link", "--from-gfir", str(graph), "--target", "final", "-o", str(final)
    )


def _payload(unit: Path, kind: str) -> Path:
    receipt = json.loads((unit / "unit.json").read_text(encoding="utf-8"))
    return unit / receipt["files"][kind]


def _reject(result, artifact: Path, diagnostic: str) -> None:
    assert result.returncode == 1, result.stdout + result.stderr
    assert "Traceback" not in result.stderr and "Assertion failed" not in result.stderr
    assert re.search(diagnostic, result.stderr, re.I), result.stderr
    assert not artifact.exists(), "a rejected operation published an artifact"


def _tree(unit: Path) -> dict[str, bytes]:
    return {p.name: p.read_bytes() for p in unit.iterdir() if p.is_file()}


def _write_source(directory: Path, name: str, text: str) -> Path:
    path = directory / f"{name}.py"
    path.write_text(text, encoding="utf-8")
    return path


def test_raw_memory_geometry_and_implicit_domain_survive_saved_graph(
    design_unit: Path, tmp_path: Path
) -> None:
    source = _payload(design_unit, "body").read_text(encoding="utf-8")
    assert 'element !ac.bits<13> kind "sync_mem" depth 3' in source
    assert 'element !ac.bits<13> kind "sync_mem" depth 1' in source
    assert 'element !ac.bits<16> kind "byte_mem" depth 5' in source
    assert 'element !ac.bits<32> kind "sync_mem" depth 4' in source
    assert 'kind "sync_mem_dp" depth 3' in source

    pair = '!ac.struct<"memory_suite.design.Pair13">'
    geometries = {
        # Kind, depth, payload type, raw pin types, number of physical memories.
        "Sync": ("sync_mem", 3, 13, (1, 2, 1, 2, 13, 2), 2),
        "Dual": ("sync_mem_dp", 3, pair, (1, 2, 1, 2, 1, 2, pair, 2), 1),
        "Byte": ("byte_mem", 5, 16, (3, 1, 3, 16, 2), 1),
        "DepthOne": ("sync_mem", 1, 13, (1, 1, 1, 1, 13, 2), 1),
        "Forward": ("sync_mem", 3, 13, (1, 2, 1, 2, 13, 2), 2),
        "Sync32": ("sync_mem", 4, 32, (1, 2, 1, 2, 32, 4), 1),
    }
    for top, (kind, depth, element, pin_types, count) in geometries.items():
        graph, final = tmp_path / f"{top}.gfir", tmp_path / f"{top}.ac"
        _ok(_link((design_unit,), f"design.{top}", graph))
        receipt = json.loads((graph / "gfir.json").read_text(encoding="utf-8"))
        compact = (graph / receipt["design"]["path"]).read_text(encoding="utf-8")
        element = f"!ac.bits<{element}>" if isinstance(element, int) else element
        spec = f'access = "raw", depth = {depth} : i64, element = {element}, kind = "{kind}"'
        memories = [line for line in compact.splitlines() if 'native "memory"' in line]
        assert len(memories) == count and all(
            spec in memory for memory in memories
        ), memories
        ports = ", ".join(
            f"!ac.bits<{pin}>" if isinstance(pin, int) else pin for pin in pin_types
        )
        calls = [
            line
            for line in compact.splitlines()
            if "gfir.call" in line and '["raw"]' in line
        ]
        assert len(calls) == count and all(
            f": ({ports}) ->" in call for call in calls
        ), calls

        _ok(_refine(graph, final))
        hardware = final.read_text(encoding="utf-8")
        domains = re.search(
            r"ac\.domain_inputs = \{clock = (\d+) : i64, reset = (\d+) : i64\}",
            hardware,
        )
        assert domains and domains[1] != domains[2]
        assert '"pyc_clk"' in hardware and '"pyc_rst"' in hardware


def test_header_only_memory_imports_propagate_domains_across_units(
    tmp_path: Path,
) -> None:
    source = tmp_path / "source"
    source.mkdir()
    for name in ("provider", "facade", "consumer"):
        shutil.copyfile(FIXTURES / f"{name}.py", source / f"{name}.py")
    provider, facade, consumer = (
        tmp_path / name for name in ("provider", "facade", "consumer")
    )
    _ok(_compile(source / "provider.py", provider))
    (source / "provider.py").unlink()
    provider_body = _payload(provider, "body")
    provider_backup = source / "provider-body"
    provider_body.rename(provider_backup)
    _ok(_compile(source / "facade.py", facade, providers=(provider,)))
    (source / "facade.py").unlink()
    facade_body = _payload(facade, "body")
    facade_backup = source / "facade-body"
    facade_body.rename(facade_backup)
    _ok(_compile(source / "consumer.py", consumer, providers=(provider, facade)))
    missing = tmp_path / "missing"
    _reject(
        _compile(source / "consumer.py", missing),
        missing,
        r"header|import|resolve|interface",
    )
    provider_backup.rename(provider_body)
    facade_backup.rename(facade_body)

    for top in ("Middle", "Top"):
        graph, final = tmp_path / f"{top}.gfir", tmp_path / f"{top}.ac"
        _ok(_link((provider, facade, consumer), f"consumer.{top}", graph))
        _ok(_refine(graph, final))
        hardware = final.read_text(encoding="utf-8")
        assert f"{PACKAGE}.provider.Memory" in hardware
        assert '"pyc_clk"' in hardware and '"pyc_rst"' in hardware
        child_wiring = (
            "ac.instance(%arg0, %arg1, %arg2, %arg3, %arg4, %arg5, %arg6, %arg7)"
        )
        for callee in (
            ("provider.Memory", "consumer.Middle")
            if top == "Top"
            else ("provider.Memory",)
        ):
            assert f"{child_wiring} <{{callee = @{PACKAGE}.{callee}," in hardware
        assert (
            "ac.instance(%arg6, %arg7, %arg0, %arg1, %arg2, %arg3, %arg4, %arg5)"
            in hardware
        )
        assert hardware.count(
            "ac.domain_inputs = {clock = 6 : i64, reset = 7 : i64}"
        ) == (3 if top == "Top" else 2)

    header = _payload(provider, "interface")
    owner = tmp_path / "owner.json"
    verifier = [str(native_helper("design")), "--body", str(provider_body), "--header"]
    receipt = ["--verify-only", "--unit-owner-out", str(owner)]
    _ok(_run([*verifier, str(header), *receipt]))
    owner.unlink()
    broken = tmp_path / "bad.interface.sac"
    valid_text = header.read_text(encoding="utf-8")
    mutated = valid_text.replace(
        'input_names = ["ren"', 'input_names = ["wrong_ren"', 1
    )
    assert mutated != valid_text
    broken.write_text(mutated, encoding="utf-8")
    _reject(_run([*verifier, str(broken), *receipt]), owner, r"stale|differs|interface")


def test_explicit_memory_clock_and_reset_do_not_add_implicit_ports(
    tmp_path: Path,
) -> None:
    source = _write_source(
        tmp_path,
        "explicit",
        """import pycircuit as ac
from pycircuit import sync_mem

@ac.module
def Explicit(clk: bool, rst: bool, ren: bool, addr: ac.u2,
             valid: bool, data: ac.u13, strobe: ac.u2) -> {"rdata": ac.u13}:
    memory = sync_mem(T=ac.u13, ADDR_WIDTH=2, DEPTH=3)
    memory(clk=clk, rst=rst, ren=ren, raddr=addr,
           wvalid=valid, waddr=addr, wdata=data, wstrb=strobe)
    return {"rdata": memory.rdata}
""",
    )
    unit, graph, final = (
        tmp_path / "unit",
        tmp_path / "explicit.gfir",
        tmp_path / "explicit.ac",
    )
    _ok(_compile(source, unit))
    _ok(_link((unit,), "explicit.Explicit", graph))
    _ok(_refine(graph, final))
    hardware = final.read_text(encoding="utf-8")
    assert re.search(r'input_names = \["clk", "rst", "ren"', hardware)
    assert '"pyc_clk"' not in hardware and '"pyc_rst"' not in hardware


FIRST = "ram[ac.u13](ren0, raddr0, wvalid, waddr, wdata, wstrb, depth=3)"
SYNC_ADDRESS = r"(?P<prefix>^def Sync\(\s*ren0:\s*ac\.u1,\s*raddr0:\s*)ac\.u2\b"
WIDE_ADDRESS = (SYNC_ADDRESS, r"\g<prefix>ac.u3")


def _mutate_source(source: str, pattern: str, replacement: str) -> str:
    mutated, count = re.subn(pattern, replacement, source, flags=re.MULTILINE)
    assert count == 1 and mutated != source, (pattern, count)
    return mutated


@pytest.mark.parametrize(
    "pattern,replacement,diagnostic",
    [
        pytest.param(
            re.escape(FIRST),
            FIRST.replace("depth=3", "depth=0"),
            r"depth",
            id="zero-depth",
        ),
        pytest.param(
            re.escape(FIRST),
            FIRST.replace("depth=3", "depth=wdata"),
            r"depth|static",
            id="dynamic-depth",
        ),
        pytest.param(
            re.escape(FIRST),
            FIRST.replace(", depth=3", ""),
            r"depth|required|arity",
            id="missing-depth",
        ),
        pytest.param(*WIDE_ADDRESS, r"address|width", id="wide-address"),
        pytest.param(
            SYNC_ADDRESS, r"\g<prefix>ac.u1", r"address|width", id="narrow-address"
        ),
        pytest.param(
            re.escape(FIRST),
            FIRST[:-1] + ", wstrb=wstrb)",
            r"duplicate|wstrb|argument",
            id="duplicate-input",
        ),
        pytest.param(
            re.escape("    first = " + FIRST),
            "    if ren0:\n        first = " + FIRST,
            r"conditional|direct Module.body|allocation",
            id="conditional-allocation",
        ),
        pytest.param(
            re.escape("    second = ac.sync_mem"),
            "    first = wdata\n    second = ac.sync_mem",
            r"rebind|duplicate|immutable",
            id="rebound-result",
        ),
        pytest.param(
            re.escape("    first, second = ac.sync_mem_dp"),
            "    first = ac.sync_mem_dp",
            r"result|tuple|target|arity",
            id="wrong-dual-target",
        ),
        pytest.param(
            re.escape("ac.sync_mem_dp[Pair13]"),
            "ac.sync_mem_dp[ac.table[2, ac.u8]]",
            r"table|payload|element",
            id="table-payload",
        ),
        pytest.param(
            re.escape("ac.byte_mem[ac.u16]"),
            "ac.byte_mem[ac.u13]",
            r"align|width|byte",
            id="byte-alignment",
        ),
        pytest.param(
            r"(?P<prefix>^def Sync\(\s*)(?=ren0:)",
            r"\g<prefix>ram: ac.u13, ",
            r"ram|shadow|binding|unsupported",
            id="shadowed-builtin",
        ),
    ],
)
def test_raw_memory_rejects_invalid_source_without_publication(
    tmp_path: Path, pattern: str, replacement: str, diagnostic: str
) -> None:
    original = (FIXTURES / "design.py").read_text(encoding="utf-8")
    invalid = _mutate_source(original, pattern, replacement)
    path = _write_source(tmp_path, "failed", invalid)
    unit = tmp_path / "unit"
    _reject(_compile(path, unit), unit, diagnostic)


def test_rejected_memory_replacement_preserves_the_sac_pair(tmp_path: Path) -> None:
    original = (FIXTURES / "design.py").read_text(encoding="utf-8")
    path = _write_source(tmp_path, "design", original)
    unit = tmp_path / "unit"
    _ok(_compile(path, unit))
    before = _tree(unit)
    path.write_text(_mutate_source(original, *WIDE_ADDRESS), encoding="utf-8")
    rejected = _compile(path, unit, replace=True)
    assert rejected.returncode == 1 and re.search(
        r"address|width", rejected.stderr, re.I
    )
    assert _tree(unit) == before


def test_raw_memory_does_not_bypass_module_body_validation(tmp_path: Path) -> None:
    original = (FIXTURES / "design.py").read_text(encoding="utf-8")
    source = original.replace(
        "    return BitsResult(r0=first, r1=second)",
        "    unused = unsupported_runtime_expression(first)\n"
        "    return BitsResult(r0=first, r1=second)",
        1,
    )
    unit = tmp_path / "unit"
    _reject(
        _compile(_write_source(tmp_path, "invalid_body", source), unit),
        unit,
        r"unsupported|unknown",
    )


def test_combinational_memory_feedback_is_rejected(tmp_path: Path) -> None:
    path = _write_source(
        tmp_path,
        "cycle",
        """import pycircuit as ac
@ac.struct
class Result:
    value: ac.u16
@ac.module
def Cycle(write: ac.u1, addr: ac.u3, data: ac.u16, strobe: ac.u2) -> Result:
    first = ac.byte_mem[ac.u16](second[0:3], write, addr, data, strobe, depth=5)
    second = ac.byte_mem[ac.u16](first[0:3], write, addr, data, strobe, depth=5)
    return Result(value=first)
""",
    )
    unit = tmp_path / "unit"
    _ok(_compile(path, unit))
    graph = tmp_path / "cycle.gfir"
    linked = _link((unit,), "cycle.Cycle", graph)
    if linked.returncode:
        _reject(linked, graph, r"cycl|feedback")
    else:
        final = tmp_path / "cycle.ac"
        _reject(_refine(graph, final), final, r"cycl|feedback")


def _work_lines(stdout: str) -> list[str]:
    return [line for line in stdout.splitlines() if line.startswith("WORK ")]


def _generated(
    output: Path, target: str, *, suffix: str | None = None, role: str | None = None
):
    receipt = json.loads(
        (output / target / "generated.json").read_text(encoding="utf-8")
    )
    return [
        str(output / target / item["path"])
        for item in receipt["files"]
        if (suffix is None or item["path"].endswith(suffix))
        and (role is None or item["role"] == role)
    ]


def _execute_oracles(
    tmp_path: Path,
    unit: Path,
    top: str,
    kind: int,
    defines: list[str],
    frames,
    fault_rows=None,
) -> None:
    graph, final = tmp_path / "top.gfir", tmp_path / "design_top.ac"
    _ok(_link((unit,), top, graph))
    _ok(_refine(graph, final))
    for target in ("cpp", "verilog"):
        _ok(_cli("emit", str(final), "--target", target, "-o", str(tmp_path / target)))

    rowfile = tmp_path / "rows.txt"
    rowfile.write_text(
        "".join(" ".join(map(str, row)) + "\n" for row in frames), encoding="utf-8"
    )
    rtl_rowfile = rowfile
    fault_file = tmp_path / "fault-rows.txt"
    if fault_rows is not None:
        fault_file.write_text(
            "".join(
                f"{phase} {row} {address} {value}\n"
                for phase, (row, address, value) in fault_rows.items()
            ),
            encoding="utf-8",
        )
        rtl_rowfile = tmp_path / "rtl-rows.txt"
        # Preserve full-width unsigned wanted and mask bits in the RTL reader.
        rtl_rowfile.write_text(
            "".join(
                " ".join(
                    f"{value:x}" if column in (8, 9) else str(value)
                    for column, value in enumerate(row)
                )
                + "\n"
                for row in frames
            ),
            encoding="utf-8",
        )

    install = _install()
    runtime = next(
        (
            install / name
            for name in ("lib/libpyc6_runtime.a", "lib64/libpyc6_runtime.a")
            if (install / name).is_file()
        ),
        None,
    )
    assert runtime, f"candidate Runtime archive missing in {install}"
    runner = tmp_path / "runner"
    _ok(
        _run(
            [
                os.environ.get("CXX", "c++"),
                "-std=c++20",
                "-pthread",
                f"-DMEM_KIND={kind}",
                *defines,
                f"-I{install / 'include'}",
                f"-I{tmp_path / 'cpp'}",
                str(FIXTURES / "memory_driver.cpp"),
                *_generated(tmp_path, "cpp", suffix=".cpp"),
                str(runtime),
                "-o",
                str(runner),
            ],
            timeout=240,
        )
    )
    traces = []
    for workers in (1, 2):
        result = _ok(
            _run(
                [
                    str(runner),
                    str(workers),
                    str(rowfile),
                    *([str(fault_file)] if fault_rows is not None else []),
                ]
            )
        )
        (tmp_path / f"native-{workers}.stdout").write_text(result, encoding="utf-8")
        assert result.splitlines()[-1] == "PASS"
        if fault_rows is not None:
            assert [
                line for line in result.splitlines() if line.startswith("CHECK ")
            ] == [f"CHECK {phase} X Z discard retry reset-RAM" for phase in fault_rows]
        traces.append(_work_lines(result))
    assert traces[0] == traces[1] and len(traces[0]) == len(frames)

    rtl = _generated(tmp_path, "verilog", role="rtl")
    rtl.sort(key=lambda path: (Path(path).name != "design_top.sv", path))
    library = [str(path) for path in sorted((install / "include/verilog").glob("*.v"))]
    inputs = [*defines, *library, *rtl, str(FIXTURES / "memory_driver.sv")]
    verilator = shutil.which("verilator")
    iverilog, vvp = shutil.which("iverilog"), shutil.which("vvp")
    assert (
        verilator and iverilog and vvp
    ), "the nightly Memory oracle needs all RTL tools"
    verilator_build = tmp_path / "rtl-build"
    _ok(
        _run(
            [
                verilator,
                "--binary",
                "--timing",
                "--top-module",
                "tb",
                "--prefix",
                "Vmemory",
                "--Mdir",
                str(verilator_build),
                "-j",
                "2",
                "-Wno-fatal",
                *inputs,
            ],
            timeout=240,
        )
    )
    binary = tmp_path / "rtl-four-state"
    _ok(_run([iverilog, "-g2012", "-s", "tb", "-o", str(binary), *inputs]))
    for model, command in (
        ("verilator", [str(verilator_build / "Vmemory")]),
        ("icarus", [vvp, str(binary)]),
    ):
        result = _ok(_run([*command, f"+rows={rtl_rowfile}"]))
        (tmp_path / f"{model}.stdout").write_text(result, encoding="utf-8")
        assert _work_lines(result) == traces[0]


@pytest.mark.parametrize(
    "top,kind,width,address_width,depth,scenario",
    KERNELS,
    ids=[scenario or top for top, _, _, _, _, scenario in KERNELS],
)
def test_raw_memory_kernel_matches_independent_rtl_and_native_trace(
    design_unit: Path,
    tmp_path: Path,
    top: str,
    kind: int,
    width: int,
    address_width: int,
    depth: int,
    scenario: str | None,
) -> None:
    frames = rows(kind, width, depth, scenario)
    defines = [
        f"-DMEM_WIDTH={width}",
        f"-DMEM_ADDR_WIDTH={address_width}",
        f"-DMEM_FRAMES={len(frames)}",
    ]
    _execute_oracles(tmp_path, design_unit, f"design.{top}", kind, defines, frames)


@pytest.mark.parametrize("mode,top", enumerate(PROTOCOLS), ids=PROTOCOLS)
def test_raw_memory_protocol_matches_trace_and_fault_replays(
    protocol_unit: Path,
    tmp_path: Path,
    mode: int,
    top: str,
) -> None:
    frames, events, faults = protocol_rows(mode)
    (tmp_path / "oracle-events.json").write_text(
        json.dumps(events, indent=2) + "\n", encoding="utf-8"
    )
    request_bits = 28 if mode in (3, 5, 6) else 29
    result_bits = 64 if mode >= 5 else request_bits + 4
    defines = [
        "-DMEM_WIDTH=16",
        "-DMEM_ADDR_WIDTH=4",
        f"-DMEM_FRAMES={len(frames)}",
        f"-DMEM_PROTOCOL={mode}",
        f"-DREQUEST_BITS={request_bits}",
        f"-DRESULT_BITS={result_bits}",
        *(["-DSHARED_PROTOCOL"] if mode >= 5 else []),
    ]
    _execute_oracles(
        tmp_path, protocol_unit, f"protocol.{top}", 3, defines, frames, faults
    )
