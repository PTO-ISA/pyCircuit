"""Independent physical-edge proof for a plain DFF in a clocked design."""

from __future__ import annotations

from pathlib import Path

import pytest
from test_physical_rtl_export import fault_details, simulate
from test_source_system_execution import _cli, _compile, _ok

pytestmark = pytest.mark.system

_SOURCE = """\
import pycircuit as ac

@ac.module
def Capture(incoming: ac.u8) -> ac.u8:
    saved: ac.u8 = 7
    @ac.rule
    def update():
        saved = incoming
    return saved

@ac.module
def ConditionalCapture(incoming: ac.u8, enabled: ac.u1) -> ac.u8:
    saved: ac.u8 = 9
    @ac.rule
    def update():
        if enabled:
            saved = incoming
    return saved

@ac.module
def Top(incoming: ac.u8, other: ac.u8, enabled: ac.u1) -> tuple[ac.u8, ac.u8]:
    first = Capture(incoming)
    second = ConditionalCapture(other, enabled)
    return first, second
"""


def test_physical_plain_dff_commits_four_state_data_and_freezes_on_failed_epoch(
    tmp_path: Path,
) -> None:
    source = tmp_path / "source"
    source.mkdir()
    (source / "storage.py").write_text(_SOURCE, encoding="utf-8")
    unit, gfir = tmp_path / "unit", tmp_path / "structured"
    final = tmp_path / "final.ac"
    _ok(_compile(source, "storage.py", unit, ir="sac"))
    _ok(
        _cli(
            "link",
            str(unit),
            "--top",
            "checks.storage.Top",
            "--target",
            "gfir",
            "-o",
            str(gfir),
        )
    )
    _ok(_cli("link", "--from-gfir", str(gfir), "--target", "final", "-o", str(final)))
    output = tmp_path / "rtl"
    _ok(
        _cli(
            "emit",
            str(final),
            "--target",
            "verilog",
            "--rtl-mode",
            "physical",
            "-o",
            str(output),
        )
    )

    transcript = simulate(
        output,
        tmp_path,
        """
if(result_0!==7 || result_1!==9)$fatal(1,"reset images");
edge_up();
if(result_0!==8'h3c || result_1!==8'h23)$fatal(1,"known commit");
edge_down();incoming=8'b10xz0011;other=8'h58;edge_up();
if(result_0!==8'b10xz0011 || result_1!==8'h58)$fatal(1,"X/Z payload commit");
edge_down();enabled=1'bx;incoming=8'hff;other=8'hee;edge_up();
if(result_0!==8'b10xz0011 || result_1!==8'h58)$fatal(1,"failed edge committed");
edge_down();enabled=1;incoming=8'h44;other=8'h33;edge_up();
if(result_0!==8'b10xz0011 || result_1!==8'h58)$fatal(1,"fault did not stay latched");
""",
        initial="incoming=8'h3c;other=8'h23;enabled=1;",
    )
    failures = fault_details(transcript)
    assert [(row["kind"], row["reason"]) for row in failures] == [
        ("primitive_control", "enable_unknown"),
    ]
    assert failures[0]["values"]["enable"]["bits"] == "x"
    text = final.read_text(encoding="utf-8")
    allocations = [
        line
        for line in text.splitlines()
        if "ac.instance" in line and 'instance_name = "saved"' in line
    ]
    assert len(allocations) == 2
    assert any("callee = @pycircuit.__builtins__.dff," in line for line in allocations)
    assert any("callee = @pycircuit.__builtins__.dffe," in line for line in allocations)
    physical = (output / "sources/checks/storage.v").read_text(encoding="utf-8")
    assert " dff #(" in physical
    assert " dffe #(" in physical
