"""Actual owner aliases observe candidates; ordinary value calls stay isolated."""

from __future__ import annotations

import ast
import hashlib
import json
import os
import re
import shutil
from pathlib import Path

import pytest
from test_source_system_execution import (
    FIXTURE,
    _bundle,
    _cli,
    _compile,
    _install,
    _ok,
    _records,
    _run,
)

pytestmark = pytest.mark.system


def _run_address_grants_rtl(rtl: Path, tmp_path: Path):
    testbench = tmp_path / "address_grants_rtl.sv"
    testbench.write_text(
        """\
module address_grants_rtl;
  logic clk=0, rst=0, permit=0, i=0, j=1, allow=1;
  logic [2:0] phase=0;
  logic [7:0] a=17, b=34;
  wire [63:0] result;
  wire complete, sampling_error, error;
  pyc_root dut(.req_a(1'b1), .req_b(1'b1), .i(i), .j(j),
    .write_a(a), .write_b(b), .allow(allow), .result(result),
    .pyc_7079635f636c6b(clk), .pyc_7079635f727374(rst),
    .pyc_phase(phase), .pyc_root_commit_ok(permit),
    .pyc_check_complete(complete), .pyc_sampling_error(sampling_error),
    .pyc_local_error(error));

  task automatic prepare(input logic expected_error);
    #1; phase=1; #1;
    if (complete !== 1 || sampling_error !== 0 || error !== expected_error)
      $fatal(1, "incorrect prepared checks: %b/%b/%b", complete,sampling_error,error);
  endtask
  task automatic commit;
    permit=1; phase=2; #1; phase=0; permit=0; #1;
  endtask
  task automatic discard;
    permit=0; phase=3; #1; phase=0; #1;
  endtask
  task automatic check_value(input logic [63:0] expected);
    if (result !== expected) $fatal(1, "expected %h, got %h",expected,result);
  endtask

  initial begin
    #1; permit=1; phase=4; #1; commit();
    prepare(0); check_value(64'h1122); commit();
    clk=1; prepare(0); check_value(64'h1122); discard();
    prepare(0); check_value(64'h1122); commit();
    clk=0; a=51; b=68; prepare(0); check_value(64'h11ee22dd11223344); commit();
    clk=1; allow=0; prepare(1); discard();
    allow=1; prepare(0); check_value(64'h11ee22dd11223344); commit();
    clk=0; prepare(0); check_value(64'h33cc44bb33443344); commit();
    // A collision at the same address denies only the second Rule's write.
    i=0; j=0; a=85; b=102; clk=1; prepare(0); commit();
    clk=0; prepare(0); check_value(64'h55aa44bb55445566); discard();
    $display("ADDRESS_GRANTS_RTL_OK"); $finish;
  end
endmodule
""",
        encoding="utf-8",
    )
    build = tmp_path / "verilated"
    _ok(
        _run(
            [
                "verilator",
                "--binary",
                "--timing",
                "-Wno-fatal",
                "-Wno-BLKANDNBLK",
                "--top-module",
                "address_grants_rtl",
                "--Mdir",
                str(build),
                str(_install() / "include/verilog/dffe.v"),
                str(rtl / "design_top.sv"),
                *map(str, sorted((rtl / "sources").rglob("*.v"))),
                str(testbench),
            ]
        )
    )
    assert "ADDRESS_GRANTS_RTL_OK" in _ok(_run([str(build / "Vaddress_grants_rtl")]))


def test_table_field_writers_obey_their_address_grants(tmp_path):
    test_inputs = Path(__file__).resolve().parents[1] / "compiler/lit/Source/Inputs"
    fixture = test_inputs / "source_check_execution/address_grants.py"
    source = tmp_path / fixture.name
    shutil.copyfile(fixture, source)
    unit = tmp_path / "unit"
    _ok(_compile(tmp_path, source.name, unit))
    top = "checks.address_grants.Top"
    gfir = tmp_path / "gfir"
    _ok(_cli("link", str(unit), "--top", top, "--target", "gfir", "-o", str(gfir)))
    assembly = (gfir / "design.gfir.mlir").read_text(encoding="utf-8")
    assert assembly.count("gfir.var @entries") == 1
    assert assembly.count("row_fields") == 4
    assert "ac.sampled_admission" not in assembly and "ac.table.map" not in assembly
    effects = [line for line in assembly.splitlines() if "gfir.effect assert" in line]
    assert len(effects) == 2
    assert all(
        "source_site = array<i32:" in line and "location =" not in line
        for line in effects
    )
    forged_site = tmp_path / "wrong-source-site.mlir"
    bad_effect = re.sub(
        r"source_site = array<i32:[^>]+>",
        "source_site = array<i32: 200, 0, 0>",
        effects[0],
    )
    forged_site.write_text(
        assembly.replace(effects[0], bad_effect, 1), encoding="utf-8"
    )
    invalid_site = _run(
        [
            str(_install() / "bin/pycircuit-opt"),
            str(forged_site),
            "--gfir-verify",
        ]
    )
    assert invalid_site.returncode != 0
    assert (
        "source_site must resolve to an authored effect location" in invalid_site.stderr
    )

    final = tmp_path / "final.ac"
    _ok(_cli("link", "--from-gfir", str(gfir), "--target", "final", "-o", str(final)))
    install = _install()
    assembly = final.read_text(encoding="utf-8")
    field_a = 'selectors = [{index = 0 : i64}, {field = "a"}]'
    field_b = 'selectors = [{index = 0 : i64}, {field = "b"}]'
    assert assembly.count(field_a) == assembly.count(field_b) == 2
    forged = tmp_path / "wrong-field.ac"
    forged.write_text(assembly.replace(field_a, field_b, 1), encoding="utf-8")
    validation = _run(
        [str(install / "bin/pycircuit-opt"), str(forged), "--ac-verify-hardware"]
    )
    assert validation.returncode != 0
    assert (
        "selected-write data/mask does not share the exact address and selected field"
        in validation.stderr
    )

    rtl = tmp_path / "rtl"
    _ok(_cli("emit", str(final), "--target", "verilog", "-o", str(rtl)))
    _run_address_grants_rtl(rtl, tmp_path)
    emitted = tmp_path / "cpp"
    _ok(_cli("emit", str(final), "--target", "cpp", "-o", str(emitted)))
    sources = sorted(emitted.rglob("*.cpp"))
    sources = [part for part in sources if part.name != "simulation_main.cpp"]
    assert sources
    runner = tmp_path / "address-oracle"
    _ok(
        _run(
            [
                os.environ.get("CXX", "c++"),
                "-std=c++20",
                "-O0",
                "-pthread",
                "-DT3_CASE=6",
                f"-I{install / 'include'}",
                f"-I{emitted}",
                str(test_inputs / "source-check-execution.cpp"),
                *map(str, sources),
                str(install / "lib/libpyc6_runtime.a"),
                "-o",
                str(runner),
            ]
        )
    )
    traces = [_ok(_run([str(runner), workers])) for workers in ("1", "2")]
    assert traces[0] == traces[1]
    assert (
        "DIRECT address-domains-owner-check-suffix-discard-clock-rollback" in traces[0]
    )
    rows = {
        fields[1]: fields[2:]
        for fields in map(str.split, traces[0].splitlines())
        if fields[:1] == ["ROW"]
    }
    expected = {
        "address-low": (1, 0x1122),
        "address-rise": (2, 0x1122),
        "address-observe": (3, 0x11EE22DD11223344),
        "address-host-reset": (1, 0x3344),
        "address-observe-reset": (2, 0x33CC44BB33443344),
    }
    for label, (epoch, value) in expected.items():
        row = rows[label]
        assert row[:4] == ["1", str(epoch), "0", "-"]
        assert row[8:] == ["1", f"{value:064b}"]
    assertion = min(
        (
            node
            for node in ast.walk(ast.parse(fixture.read_text(encoding="utf-8")))
            if isinstance(node, ast.Assert)
        ),
        key=lambda node: node.lineno,
    )
    for label in ("address-failure", "address-terminal"):
        row = rows[label]
        assert row[:3] == ["3", "3", "3"] and row[8:] == ["0", "-"]
        assert bytes.fromhex(row[3]).decode() == "source_check_failed"
        assert bytes.fromhex(row[4]).decode() == "address grant suffix"
        assert bytes.fromhex(row[5]).decode() == "root"
        location = json.loads(bytes.fromhex(row[6]))
        assert location == {
            "path": fixture.name,
            "line": assertion.lineno,
            "column": assertion.col_offset + 1,
            "end_line": assertion.end_lineno,
            "end_column": assertion.end_col_offset + 1,
        }
        check = json.loads(bytes.fromhex(row[7]))
        assert check["check"]["site"]["definition"] == top
    assert rows["address-failure"][6:8] == rows["address-terminal"][6:8]

    original = final.read_bytes()
    invalid = fixture.read_text(encoding="utf-8").replace(
        "grant_b = req_b & (~grant_a | (i != j))",
        "grant_b = req_b",
    )
    assert invalid != source.read_text(encoding="utf-8")
    source.write_text(invalid, encoding="utf-8")
    bad_unit = tmp_path / "bad-unit"
    _ok(_compile(tmp_path, source.name, bad_unit))
    rejected = _cli("link", str(bad_unit), "--top", top, "-o", str(final), "--replace")
    assert rejected.returncode != 0
    assert (
        "unordered writers have a possible field/address collision" in rejected.stderr
    )
    assert final.read_bytes() == original


def _verified_generic_final(tmp_path, text):
    source = tmp_path / "design.py"
    source.write_text(text, encoding="utf-8")
    unit, graph, final = (tmp_path / name for name in ("unit", "gfir", "final.ac"))
    _ok(_compile(tmp_path, source.name, unit))
    _ok(
        _cli(
            "link",
            str(unit),
            "--top",
            "checks.design.Top",
            "--target",
            "gfir",
            "-o",
            str(graph),
        )
    )
    _ok(_cli("link", "--from-gfir", str(graph), "--target", "final", "-o", str(final)))
    optimizer = str(_install() / "bin/pycircuit-opt")
    return _ok(
        _run([optimizer, str(final), "--ac-verify-hardware", "--mlir-print-op-generic"])
    )


def _native_operands(line):
    return re.search(r'"ac\.[\w.]+"\(([^)]*)\)', line)[1].split(", ")


def _replace_native_operand(line, index, value):
    operands = _native_operands(line)
    updated = list(operands)
    assert operands[index] != value
    updated[index] = value
    return line.replace(f"({', '.join(operands)})", f"({', '.join(updated)})", 1)


def _reject_forged_final(tmp_path, original, name, operation, changed, diagnostic):
    assert changed != operation and original.count(operation) == 1
    forged = tmp_path / (name + ".ac")
    forged.write_text(original.replace(operation, changed, 1), encoding="utf-8")
    optimizer = str(_install() / "bin/pycircuit-opt")
    _ok(_run([optimizer, str(forged), "--mlir-print-op-generic"]))
    output = tmp_path / (name + ".out.ac")
    verified = _run([optimizer, str(forged), "--ac-verify-hardware", "-o", str(output)])
    assert verified.returncode == 1 and diagnostic in verified.stderr, verified.stderr
    assert not output.exists()


def test_write_domain_proof_binds_exact_address_rhs_and_committed_q(tmp_path):
    fixture = (
        FIXTURE.parents[2]
        / "compiler/lit/Source/Inputs/source_check_execution/address_grants.py"
    )
    source = (
        fixture.read_text(encoding="utf-8")
        .replace("ac.u8", "ac.u4")
        .replace("i: ac.u1, j: ac.u1", "i: ac.u4, j: ac.u4")
        .replace("ac.table[2, Entry]", "ac.table[16, Entry]")
        .replace("^ 255", "^ 15")
    )
    actual = _verified_generic_final(tmp_path, source)
    lines = actual.splitlines()
    selected, following, *_ = [
        i
        for i, line in enumerate(lines)
        if '"ac.table.map"(' in line and "array<i32: 4, 0>" in line
    ]
    _, _, address, payload, _ = re.findall(r"(%arg\d+):", lines[selected + 1])
    extract = lines[selected + 2]
    assert '"ac.bits.extract"(' in extract and _native_operands(extract) == [address]
    equality = lines[selected + 3]
    assert '"ac.bits.compare"(' in equality and 'predicate = "eq"' in equality
    merge = lines[selected + 4]
    assert '"ac.value.merge"(' in merge and _native_operands(merge)[2] == payload
    first_data = re.search(r"(%\d+):2 =", lines[selected])[1] + "#0"
    next_write = lines[following]
    assert _native_operands(next_write)[0] == first_data
    before_first_write = _native_operands(lines[selected])[0]
    storage = next(
        line
        for line in lines
        if '"ac.collection"(' in line and 'instance_name = "entries"' in line
    )
    committed = re.search(r"(%\d+) =", storage)[1]
    initial = _native_operands(storage)[4]
    composition = next(
        line
        for line in lines
        if '"ac.table.map"(' in line
        and "array<i32: 5, 0>" in line
        and _native_operands(line)[0] == committed
    )
    selector = 'selectors = [{index = 0 : i64}, {field = "a"}]'
    domains = next(
        line for line in lines if "write_domains = [" in line and selector in line
    )
    grant = next(
        line
        for line in lines
        if '"ac.bits.compare"(' in line and 'predicate = "ne"' in line
    )
    for name, operation, changed, diagnostic in (
        (
            "different-field",
            domains,
            domains.replace(selector, selector.replace('"a"', '"b"'), 1),
            "selected field",
        ),
        (
            "inverted-address-grant",
            grant,
            grant.replace('predicate = "ne"', 'predicate = "eq"'),
            "unordered writers have a possible field/address collision",
        ),
        (
            "rhs-as-address",
            extract,
            _replace_native_operand(extract, 0, payload),
            "selected-write equality changes its full address operand",
        ),
        (
            "address-as-rhs",
            merge,
            _replace_native_operand(merge, 2, address),
            "selected-write data/mask does not share the exact address and selected field",
        ),
        (
            "case-equality",
            equality,
            equality.replace('predicate = "eq"', 'predicate = "case_eq"'),
            "selected-write address requires ordinary four-state equality",
        ),
        (
            "initial-instead-of-table-q",
            composition,
            _replace_native_operand(composition, 0, initial),
            "write-domain unordered old-Q origin differs",
        ),
        (
            "stale-candidate",
            next_write,
            _replace_native_operand(next_write, 0, before_first_write),
            "indexed write candidate drops a selected Table predecessor",
        ),
    ):
        _reject_forged_final(tmp_path, actual, name, operation, changed, diagnostic)


def test_cross_instance_commit_proof_binds_actual_owner_and_old_q(tmp_path):
    actual = _verified_generic_final(
        tmp_path,
        """\
import pycircuit as ac

@ac.struct
class Word:
    value: ac.u8

@ac.struct
class Pair:
    left: ac.u8
    right: ac.u8

@ac.module
def Cell() -> Word:
    state: ac.u8 = 0
    @ac.method
    def write(value: ac.u8) -> None:
        state = value
    return Word(value=state)

@ac.module
def Top(a: ac.u8, b: ac.u8) -> Pair:
    left = Cell()
    right = Cell()
    @ac.rule
    def drive() -> None:
        left.write(a)
        right.write(b)
    return Pair(left=left.value, right=right.value)
""",
    )
    allocations = {
        name: next(
            line
            for line in actual.splitlines()
            if '"ac.instance"(' in line and f'instance_name = "{name}"' in line
        )
        for name in ("state", "left", "right")
    }
    sibling_inputs = _native_operands(allocations["right"])
    for index, role in ((2, "data"), (3, "enable")):
        left = allocations["left"]
        _reject_forged_final(
            tmp_path,
            actual,
            f"foreign-owner-{role}",
            left,
            _replace_native_operand(left, index, sibling_inputs[index]),
            f"write-domain single whole-owner {role} origin differs",
        )
    storage = allocations["state"]
    committed = re.search(r"(%\d+) =", storage)[1]
    incoming = next(
        line
        for line in actual.splitlines()
        if '"ac.value.merge"(' in line and _native_operands(line)[0] == committed
    )
    _reject_forged_final(
        tmp_path,
        actual,
        "initial-instead-of-owner-q",
        incoming,
        _replace_native_operand(incoming, 0, _native_operands(storage)[4]),
        "write-domain incoming old-Q origin differs",
    )


def test_partial_table_formals_preserve_rows_and_unknown_payloads(tmp_path):
    source = tmp_path / "table sources"
    source.mkdir()
    (source / "formal_table.py").write_text(
        """import pycircuit as ac
@ac.rule
def put(target: ac.table[4, ac.u8], index: ac.u2, value: ac.u8) -> None:
    target[index] = value
@ac.module
def Producer(valid: ac.u1, phase: ac.u8) -> ac.u8:
    @ac.rule(guard=lambda: valid)
    def produce() -> ac.u8:
        if phase == 3:
            value = ac.four_state("xxxxxxxx")
        else:
            value = (phase + 1) * 10
        return value
    return produce
@ac.system
def Exercise():
    phase: ac.u8 = 0
    first = ac.table[4, ac.u8](init=0)
    second = ac.table[4, ac.u8](init=0)
    value = Producer(phase != 2, phase)
    @ac.rule
    def update() -> None:
        index = phase[:2]
        other = (phase + 1)[:2]
        if phase != 2:
            put(first, index, value)
            second[index] = value + 1
            put(first, index, value + 2)
            if phase != 1:
                put(first, other, value + 3)
            else:
                second[other] = value + 4
        else:
            put(first, index, value + 5)
    @ac.rule
    def observe() -> None:
        ac.log("info", "formal-table", phase,
               first[0], first[1], first[2], first[3],
               second[0], second[1], second[2], second[3])
    @ac.rule
    def tick() -> None:
        assert phase < 5, "formal-table-stop"
        phase = phase + 1
"""
    )
    unit, final = tmp_path / "unit", tmp_path / "formal-table.ac"
    _ok(_compile(source, "formal_table.py", unit))
    gfir = tmp_path / "gfir"
    _ok(
        _cli(
            "link",
            str(unit),
            "--top",
            "checks.formal_table.Exercise",
            "--target",
            "gfir",
            "-o",
            str(gfir),
        )
    )
    assembly = (gfir / "design.gfir.mlir").read_text(encoding="utf-8")
    assert assembly.count("gfir.method @__pyc_rule_put") == 1
    assert assembly.count('gfir.call self["__pyc_rule_put"]') == 4
    _ok(_cli("link", "--from-gfir", str(gfir), "--target", "final", "-o", str(final)))
    digest = hashlib.sha256(final.read_bytes()).hexdigest()
    # Independent old-Q oracle: phase 2's unavailable Producer blocks the whole
    # update. Phase 3 commits X payloads without turning them into a validity
    # failure. The later failed epoch must not publish observations.
    expected = [
        (0, 0, 0, 0, 0, 0, 0, 0, 0),
        (1, 12, 13, 0, 0, 11, 0, 0, 0),
        (2, 12, 22, 0, 0, 11, 21, 24, 0),
        (3, 12, 22, 0, 0, 11, 21, 24, 0),
        (4, "x", 22, 0, "x", 11, 21, 24, "x"),
    ]

    def value(item):
        if item["kind"] == "bits4":
            assert item["width"] == 8
            assert int(item["z"], 16) == 0
            known = int(item["known"], 16)
            assert known in (0, 255)
            return int(item["value"], 16) if known == 255 else "x"
        assert item["kind"] in ("bits", "integer")
        return int(item["value"])

    transcripts = []
    for target in ("cpp", "verilog"):
        target_root = tmp_path / target
        target_root.mkdir()
        binary = _bundle(final, target_root, target)
        for workers in (1, 2) if target == "cpp" else (1,):
            arguments = (
                ["--cycles", "6", "--workers", str(workers)]
                if target == "cpp"
                else ["+cycles=6"]
            )
            result = _run([str(binary), *arguments], timeout=30)
            assert result.returncode != 0, result.stdout + result.stderr
            logs = [row for row in _records(result.stdout) if row["kind"] == "log"]
            assert [row["spec"]["event"] for row in logs] == ["formal-table"] * 10
            assert [
                (int(row["evaluation_epoch"]), tuple(map(value, row["values"])))
                for row in logs
            ] == [
                (2 * cycle + edge, row)
                for cycle, row in enumerate(expected)
                for edge in (0, 1)
            ]
            diagnostic = result.stdout + result.stderr
            if target == "cpp":
                assert "formal-table-stop" in diagnostic
            else:
                assert "source or primitive check failed at epoch 10" in diagnostic
            transcripts.append(logs)
    assert transcripts[0] == transcripts[1] == transcripts[2]
    assert hashlib.sha256(final.read_bytes()).hexdigest() == digest


def test_local_writable_templates_and_imported_captured_owner_methods(tmp_path):
    source = tmp_path / "formal sources"
    source.mkdir()
    for filename in ("formal_alias_provider.py", "formal_alias_bench.py"):
        shutil.copy2(FIXTURE / filename, source)
    provider, consumer = tmp_path / "provider", tmp_path / "consumer"
    _ok(_compile(source, "formal_alias_provider.py", provider))
    receipt = json.loads((provider / "unit.json").read_text())
    body = provider / receipt["files"]["body"]
    hidden = tmp_path / "hidden-provider.ac"
    (source / "formal_alias_provider.py").unlink()
    body.rename(hidden)
    try:
        _ok(_compile(source, "formal_alias_bench.py", consumer, [provider]))
    finally:
        hidden.rename(body)
    final = tmp_path / "formal-system.ac"
    _ok(
        _cli(
            "link",
            str(provider),
            str(consumer),
            "--top",
            "checks.formal_alias_bench.ExerciseFormalAliases",
            "--target",
            "final",
            "-o",
            str(final),
        )
    )
    digest = hashlib.sha256(final.read_bytes()).hexdigest()
    # Each clock cycle has low/high evaluation epochs. Phase 1 denies the
    # complete alias transaction. The local template's phase 2 identity write
    # is distinct from its phase 1 no-write path despite the same numerical Q.
    expected = {
        "formal alias": [
            (0, (9, 11, 16, 16)),
            (2, (16, 18, 23, 23)),
            (3, (23, 25, 30, 30)),
        ],
        "formal value": [
            (0, (13, 13, 16, 16)),
            (2, (13, 13, 23, 23)),
            (3, (13, 13, 30, 30)),
        ],
        "formal snapshot": [(0, (9,)), (1, (16,)), (2, (16,)), (3, (23,))],
        "formal conditional": [
            (0, (19, 22)),
            (1, (22, 22)),
            (2, (22, 22)),
            (3, (22, 25)),
        ],
    }
    expected["formal forwarded"] = [
        (cycle, (before, before, before + 2, before + 1, before + 4, before + 4))
        for cycle, before in enumerate((41, 45, 49, 53))
    ]
    transcripts = []
    for target in ("cpp", "verilog"):
        target_root = tmp_path / target
        target_root.mkdir()
        binary = _bundle(final, target_root, target)
        for workers in (1, 2) if target == "cpp" else (1,):
            args = (
                ["--cycles", "4", "--workers", str(workers)]
                if target == "cpp"
                else ["+cycles=4"]
            )
            records = _records(_ok(_run([str(binary), *args], timeout=30)))
            for name, values in expected.items():
                events = [
                    row
                    for row in records
                    if row["kind"] == "log" and row["spec"]["event"] == name
                ]
                assert [
                    (
                        int(row["evaluation_epoch"]),
                        tuple(int(v["value"]) for v in row["values"]),
                    )
                    for row in events
                ] == [
                    (2 * cycle + edge, value)
                    for cycle, value in values
                    for edge in (0, 1)
                ]
            identities = {}
            for row in records:
                if row["kind"] != "log":
                    continue
                identity = json.loads(row["site"])
                assert set(identity) == {"site", "invocation", "ordinal"}
                name = row["spec"]["event"]
                assert len(identity["invocation"]) == (
                    0 if name in {"formal conditional", "formal forwarded"} else 1
                )
                for frame in identity["invocation"]:
                    assert set(frame) == {"call", "receiver"}
                assert int(row["commit_epoch"]) == int(row["evaluation_epoch"]) + 1
                if name in identities:
                    assert identities[name] == identity
                identities[name] = identity
            transcripts.append([row for row in records if row["kind"] != "result"])
    assert transcripts[0] == transcripts[1] == transcripts[2]
    assert hashlib.sha256(final.read_bytes()).hexdigest() == digest


def test_unpublished_cross_unit_rule_template_preserves_consumer(tmp_path):
    source = tmp_path / "template boundary"
    source.mkdir()
    (source / "provider.py").write_text(
        "import pycircuit as ac\n"
        "@ac.rule\ndef revise(value: ac.u8) -> None:\n    value = value + 1\n"
        "@ac.module\ndef Published() -> ac.u8:\n    return 7\n"
    )
    provider = tmp_path / "provider"
    _ok(_compile(source, "provider.py", provider))
    consumer_source = source / "consumer.py"
    consumer_source.write_text(
        "import pycircuit as ac\nfrom checks.provider import Published\n"
        "@ac.module\ndef Consumer() -> ac.u8:\n    return Published()\n"
    )
    consumer = tmp_path / "consumer"
    _ok(_compile(source, consumer_source.name, consumer, [provider]))
    before = {
        path.relative_to(consumer): path.read_bytes()
        for path in consumer.rglob("*")
        if path.is_file()
    }
    consumer_source.write_text(
        "import pycircuit as ac\nfrom checks.provider import revise\n"
        "@ac.module\ndef Consumer():\n    count: ac.u8 = 7\n"
        "    @ac.rule\n    def advance() -> None:\n        revise(count)\n"
    )
    rejected = _cli(
        "compile",
        "-c",
        str(consumer_source),
        "--source-root",
        str(source),
        "--package-prefix",
        "checks",
        "-I",
        str(provider),
        "-o",
        str(consumer),
        "--replace",
    )
    assert rejected.returncode != 0, rejected.stdout + rejected.stderr
    assert "absent from explicit headers" in rejected.stderr
    assert {
        path.relative_to(consumer): path.read_bytes()
        for path in consumer.rglob("*")
        if path.is_file()
    } == before
