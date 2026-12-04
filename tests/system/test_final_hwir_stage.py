"""The final reader accepts retained certificates and rejects old intermediates."""

import json
import re
import subprocess
from pathlib import Path

import pytest
from test_public_emit import _environment, _native

pytestmark = pytest.mark.system
FIXTURE = Path(__file__).with_name("fixtures") / "final_stage" / "entry_boundary.ac"


@pytest.mark.parametrize("marker", [4, 5, 7])
def test_final_hwir_retains_marker_compatibility(tmp_path: Path, marker: int) -> None:
    assembly = FIXTURE.read_text(encoding="utf-8").replace(
        "ac.routed_contract = 5 :", f"ac.routed_contract = {marker} :"
    )
    if marker == 4:
        assembly, removed = re.subn(
            r'  "ac.module"\(\) \(\{\n  \^bb0\(%word: !ac.bits<8>\):\n'
            r'    %result = "ac.instance"[^\n]*\n'
            r'    "ac.yield"\(%result\)[^\n]*\n'
            r'  \}\) \{sym_name = "pycircuit\.__link_entry__"[^\n]*\n',
            "",
            assembly,
        )
        assert removed == 1
        assembly = assembly.replace(
            "entry = {callee = @pycircuit.__link_entry__, parameters = [], "
            'type_arguments = []}, domain = "default", '
            "ac.entry_boundary = {logical_entry = #entry, version = 1 : i64}",
            'entry = #entry, domain = "default"',
        )
    if marker == 7:
        assembly = (
            assembly.replace(
                "^bb0(%word: !ac.bits<8>):",
                "^bb0(%clk: !ac.bits<1>, %word: !ac.bits<8>):",
            )
            .replace(
                'function_type = (!ac.bits<8>) -> !ac.bits<8>, input_names = ["word"]',
                "function_type = (!ac.bits<1>, !ac.bits<8>) -> !ac.bits<8>, "
                'input_names = ["clk", "word"], ac.domain_params = ["D"], '
                'ac.default_domain = "D", ac.domain_clock_inputs = {D = 0 : i32}',
            )
            .replace('"ac.instance"(%word)', '"ac.instance"(%clk, %word)')
            .replace(
                "occurrence = #placement} : (!ac.bits<8>)",
                'occurrence = #placement, ac.domain_bindings = {D = "D"}} '
                ": (!ac.bits<1>, !ac.bits<8>)",
            )
        )
    native = _native() / "bin"
    final = tmp_path / "final.ac"
    final.write_text(assembly, encoding="utf-8")
    environment = _environment()
    verified = subprocess.run(
        [native / "pycircuit-opt", final, "--ac-verify-hardware"],
        check=False,
        capture_output=True,
        text=True,
        env=environment,
    )
    assert verified.returncode == 0, verified.stderr
    for target in ("cpp", "verilog"):
        emitted = subprocess.run(
            [native / "pycircuit-emit", final, "--target", target],
            check=False,
            capture_output=True,
            text=True,
            env=environment,
        )
        assert emitted.returncode == 0, emitted.stderr
        assert (
            json.loads(emitted.stdout)["entry"]["definition"]
            == '@"compat.top.Passthrough"'
        )

    routed = tmp_path / "retired-routed.ac"
    routed.write_text(
        assembly.replace('ac.stage = "final"', 'ac.stage = "routed"'),
        encoding="utf-8",
    )
    runners = [[native / "pycircuit-opt", routed]]
    runners.extend(
        [native / "pycircuit-emit", routed, "--target", target]
        for target in ("cpp", "verilog")
    )
    for command in runners:
        rejected = subprocess.run(
            command, check=False, capture_output=True, text=True, env=environment
        )
        assert rejected.returncode != 0
        assert "retired Routed GFIR cannot be loaded" in rejected.stderr
