"""Exercise availability and four-state data at an actual raw FIFO boundary."""

from __future__ import annotations

import re
from pathlib import Path

import pytest
from test_public_emit import _cli, _native
from test_source_system_execution import _bundle, _ok, _records, _run

pytestmark = pytest.mark.system


def _resource_fixture_final(tmp_path: Path, name: str) -> list[str]:
    fixtures = (
        Path(__file__).resolve().parents[1]
        / "compiler/lit/Source/Inputs/source_check_execution"
    )
    unit = tmp_path / "unit"
    final = tmp_path / "final.hwir"
    _cli(
        "compile",
        "-c",
        str(fixtures / f"{name}.py"),
        "--source-root",
        str(fixtures),
        "--package-prefix",
        "proof",
        "-o",
        str(unit),
    )
    _cli("link", str(unit), "--top", f"proof.{name}.Top", "-o", str(final))
    opt = _native() / "bin/pycircuit-opt"
    return _ok(
        _run(
            [
                str(opt),
                str(final),
                "--ac-verify-hardware",
                "--mlir-print-op-generic",
            ]
        )
    ).splitlines()


def _fifo_inputs(lines: list[str]) -> dict[str, list[str]]:
    result = {}
    for line in lines:
        if "callee = @pycircuit.__builtins__.fifo_downstream_pop" not in line:
            continue
        match = re.search(r'"ac.instance"\(([^)]*)\).*instance_name = "([^"]+)"', line)
        assert match, line
        inputs, name = match.groups()
        assert name not in result
        result[name] = inputs.split(", ")
        assert len(result[name]) == 5
    return result


def test_unused_wrapper_queue_does_not_receive_the_other_instances_push(tmp_path: Path):
    lines = _resource_fixture_final(tmp_path, "resource_demand_wrapper")
    queues = _fifo_inputs(lines)
    assert len(queues) == 2
    active = next(
        inputs
        for name, inputs in queues.items()
        if name.endswith("caller.child.tokens")
    )
    idle = next(
        inputs
        for name, inputs in queues.items()
        if name.endswith("wrapper.child.tokens")
    )
    inactive = next(
        match.group(1)
        for line in lines
        if (
            match := re.match(
                r'\s*(%\d+) = "ac.bits.constant4"\(\) <{pattern = "0"}', line
            )
        )
    )
    # Neither instance pops. Only CallerA issues a push, with payload seven.
    assert idle[2] == idle[4] == active[4] == inactive
    assert active[2] != inactive
    seven = f'{active[3]} = "ac.bits.constant"() <{{value = #ac.math_int<7>}}>'
    assert any(line.lstrip().startswith(seven) for line in lines)


def test_public_bits1_can_supply_both_queue_payload_and_raw_take(tmp_path: Path):
    lines = _resource_fixture_final(tmp_path, "resource_demand_raw_bound_bits1")
    queues = _fifo_inputs(lines)
    assert len(queues) == 1
    (inputs,) = queues.values()
    # The original source deliberately uses x both as payload and as raw
    # out_ready. The two roles may refer to exactly the same SSA value.
    assert inputs[3] == inputs[4]


SOURCE = """\
import pycircuit as ac

@ac.module
def buffered(send: bool, take: bool, word: ac.u8) -> tuple[ac.u1, ac.u8]:
    @ac.rule(guard=lambda: send)
    def produce() -> tuple[ac.u1, ac.u8]:
        return True, word

    @ac.rule(guard=lambda: take)
    def consume() -> ac.u1:
        return True

    valid, data = produce
    pop_ready = consume
    ready, available, head = ac.queue[ac.u8](valid, data, pop_ready, depth=2)
    return available, head


@ac.system
def Top():
    phase: ac.u8 = 0
    word: ac.u8 = ac.four_state("101xz011")
    available, head = buffered(phase == 1, phase == 3, word)

    @ac.rule
    def observe() -> None:
        ac.log("info", "queue_status", phase, available, head)

    @ac.rule
    def tick() -> None:
        phase = phase + 1
"""


@pytest.fixture
def final(tmp_path: Path) -> Path:
    source = tmp_path / "raw.py"
    source.write_text(SOURCE)
    unit = tmp_path / "unit"
    final = tmp_path / "final.hwir"
    _cli(
        "compile",
        "--ir",
        "sac",
        "-c",
        str(source),
        "--source-root",
        str(tmp_path),
        "--package-prefix",
        "proof",
        "-o",
        str(unit),
    )
    _cli(
        "link",
        "--ir",
        "structured",
        "--target",
        "final",
        str(unit),
        "--top",
        "proof.raw.Top",
        "-o",
        str(final),
    )
    return final


@pytest.mark.parametrize("backend", ["cpp", "verilog"])
def test_guarded_raw_queue_does_not_consume_unavailable_pin_values(
    tmp_path: Path, final: Path, backend: str
) -> None:
    binary = _bundle(final, tmp_path, backend)
    for workers in (1, 2) if backend == "cpp" else (1,):
        args = (
            ["--cycles", "5", "--workers", str(workers)]
            if backend == "cpp"
            else ["+cycles=5"]
        )
        rows = _records(_ok(_run([str(binary), *args])))
        result = rows[-1]
        assert result["kind"] == "result" and result["status"] == "TERMINATED"
        logs = [row for row in rows if row["kind"] == "log"]
        assert [int(row["evaluation_epoch"]) for row in logs] == list(range(10))
        assert [int(row["values"][1]["value"]) for row in logs] == (
            [0] * 4 + [1] * 4 + [0] * 2
        )
        zero = {"kind": "integer", "value": "0"}
        token = {"kind": "bits4", "width": 8, "value": "a3", "known": "e7", "z": "08"}
        assert [row["values"][2] for row in logs] == [zero] * 4 + [token] * 4 + [
            zero
        ] * 2


@pytest.mark.parametrize(
    ("site", "diagnostic"),
    [
        ("fifo_ready", "FIFO pop control is missing its availability gate"),
        ("fifo_payload", "FIFO payload is missing its push availability gate"),
    ],
)
def test_final_rejects_bypassed_raw_queue_admission(
    tmp_path: Path, final: Path, site: str, diagnostic: str
) -> None:
    opt = _native() / "bin/pycircuit-opt"
    generic = _ok(_run([str(opt), str(final), "--mlir-print-op-generic"]))
    witness = next(line for line in generic.splitlines() if f'name = "{site}"' in line)
    match = re.search(
        r'^\s*(%\d+)\s*=\s*"ac.value.require"\([^,]+,\s*[^,]+,\s*([^)]+)\)',
        witness,
    )
    assert match
    admitted, always = match.groups()
    if site == "fifo_ready":
        original = '"ac.bits.select"(' + admitted + ","
        bypass = '"ac.bits.select"(' + always + ","
        assert generic.count(original) == 1
        content = generic.replace(original, bypass)
    else:
        # Keep the inner valid admission and bypass only the outer payload
        # gate. The two selected SSA results have the same physical type.
        control = re.search(
            r'^\s*(%\d+)\s*=\s*"ac.bits.select"\('
            + re.escape(admitted)
            + r",\s*(%\d+),",
            generic,
            re.MULTILINE,
        )
        assert control
        gate, prior = control.groups()
        fifo = next(
            line
            for line in generic.splitlines()
            if '"ac.instance"' in line
            and "callee = @pycircuit.__builtins__.fifo_local" in line
        )
        operands, end, rest = fifo.partition(") <{")
        assert end and operands.count(f", {gate},") == 1
        replacement = operands.replace(f", {gate},", f", {prior},") + end + rest
        content = generic.replace(fifo, replacement)
    tampered = tmp_path / "bypassed.hwir"
    tampered.write_text(content, encoding="utf-8")
    result = _run([str(opt), str(tampered), "--ac-verify-hardware"])
    assert result.returncode != 0
    assert diagnostic in result.stderr


def test_final_queue_external_credits_authenticate_inventory_and_actual_ssa(
    tmp_path: Path,
) -> None:
    optimizer = str(_native() / "bin" / "pycircuit-opt")
    assembly = "\n".join(_resource_fixture_final(tmp_path, "resource_demand")) + "\n"
    original = tmp_path / "original.mlir"
    original.write_text(assembly, encoding="utf-8")
    _ok(_run([optimizer, str(original), "--ac-verify-hardware"]))

    external = re.search(r"external_pops = \[(.*?)\], incoming =", assembly)
    assert external
    rows = re.split(r", (?={capture = )", external[1])
    captures = [int(row.split(" = ", 1)[1].split()[0]) for row in rows]
    assert len(captures) == 3
    rule = re.search(r'("ac.rule"\()([^)]*)(\) <{name = "drive")', assembly)
    assert rule
    operands = rule[2].split(", ")
    left, right = captures[:2]
    assert operands[left] != operands[right]
    operands[left], operands[right] = operands[right], operands[left]
    swapped = assembly[: rule.start(2)] + ", ".join(operands) + assembly[rule.end(2) :]

    for name, mutant, diagnostic in (
        (
            "missing",
            assembly.replace("external_pops = [" + external[1] + "], ", "", 1),
            "external Queue routes differ from complete downstream-pop resource inventory",
        ),
        (
            "empty",
            assembly.replace(external[1], "", 1),
            "queue wiring raw layout requires closed queue/incoming/writer rows",
        ),
        (
            "duplicate",
            assembly.replace(external[1], external[1] + ", " + rows[0], 1),
            "external Queue routes differ from complete downstream-pop resource inventory",
        ),
        (
            "other-actual-queue",
            swapped,
            "prospective Queue union differs from its complete contributor inventory",
        ),
    ):
        assert mutant != assembly
        path = tmp_path / f"{name}.mlir"
        path.write_text(mutant, encoding="utf-8")
        failed = _run([optimizer, str(path), "--ac-verify-hardware"])
        assert failed.returncode != 0
        assert diagnostic in failed.stderr
