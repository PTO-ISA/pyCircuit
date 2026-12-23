"""Verify complete public log samples and the actual nested storage owners."""

import argparse
import hashlib
import json
import re
from pathlib import Path

from run import logged_controls

parser = argparse.ArgumentParser()
parser.add_argument("--repo", required=True)
parser.add_argument("--scratch", required=True)
args = parser.parse_args()
root = Path(args.repo).resolve()
gate = Path(args.scratch).resolve()
fixture = Path(__file__).resolve().parent
vectors = root / "tests/compiler/oracles/history_slot_issue/vectors.json"


def published_interface(name):
    unit = gate / (name + "-unit")
    receipt = json.loads((unit / "unit.json").read_text())
    assert receipt["kind"] == "pycircuit-acir-unit", receipt
    assert receipt["source"] == {
        "package": "history_slot_issue", "path": name + ".py"
    }, receipt
    interface = unit / receipt["files"]["interface"]
    assert interface.suffix == ".acir", receipt
    return interface


def sha(p):
    return hashlib.sha256(p.read_bytes()).hexdigest()


def pack(value):
    if not isinstance(value, dict):
        return int(value)
    if set(value) == {"value"}:
        return int(value["value"])
    if set(value) == {"tag", "valid"}:
        return (int(value["tag"]) << 1) | int(value["valid"])
    result = 0
    for field, width in (
        ("valid", 1),
        ("age", 8),
        ("src0_tag", 8),
        ("src0_ready", 1),
        ("src1_tag", 8),
        ("src1_ready", 1),
    ):
        result = (result << width) | int(value[field])
    return result


receipt = json.loads((gate / "receipt.json").read_text())
assert sha(vectors) == receipt["before"][str(vectors)]
assert receipt["unchanged"] and len(receipt["records"]) == 27
records = []
for name, case in json.loads(vectors.read_text())["executable"].items():
    for backend in ("workers1", "workers2"):
        path = gate / (name + "-" + backend + ".stdout")
        assert path.is_file(), path
        by_epoch, public_logs = logged_controls(path.read_text(), len(case["rows"]))
        for epoch, events in by_epoch.items():
            row = case["rows"][epoch // 2]
            assert events["epoch"] == epoch // 2, (name, backend, epoch)
            for key, value in row["controls"].items():
                assert events[key] == pack(value), (
                    name,
                    backend,
                    epoch,
                    key,
                    events[key],
                    value,
                )
        records.append(
            {
                "case": name,
                "backend": backend,
                "epochs": len(case["rows"]),
                "physical_work_samples": len(by_epoch),
                "public_logs": public_logs,
                "stdout_sha256": sha(path),
            }
        )
cpp = gate / "mailbox_original_body/cpp/sources/history_slot_issue"
providers = (cpp / "providers.hpp").read_text()
nested = providers.split("class pyc_family_nested_mailbox final {", 1)[1].split(
    "class nested_mailbox final", 1
)[0]
children = re.findall(
    r"  std::shared_ptr<.*pyc_family_(valid_cell|payload_cell)<pyc_count>> (\w+);",
    nested,
)
assert sorted(x[0] for x in children) == ["payload_cell", "valid_cell"], children
owners = {}
for name in ("valid_cell", "payload_cell"):
    path = cpp / (name + ".hpp")
    text = path.read_text()
    declarations = re.findall(
        r"  std::shared_ptr<gfsim::collection_storage<::gfsim::dffe_kernel<.*>>> (\w+);",
        text,
    )
    assert declarations == ["pyc_instance_q_state"], declarations
    interface = published_interface(name)
    declaration = next(
        line for line in interface.read_text().splitlines()
        if f"ac.source.module.import @history_slot_issue.{name}.{name}(" in line
    )
    assert 'input_names = ["en", "d"]' in declaration and 'kind = "clocked"' in declaration
    owners[name] = {
        "storage": declarations,
        "header_sha256": sha(path),
        "published_interface_sha256": sha(interface),
    }
rtl = gate / "mailbox_original_body/verilog/sources/history_slot_issue"
for name in owners:
    path = rtl / (name + ".v")
    text = path.read_text()
    assert text.count("  dffe #(") == 1
    assert ".pyc_managed(1'b1)" in text
    owners[name]["rtl_sha256"] = sha(path)
rtl_nested = (
    (rtl / "providers.v")
    .read_text()
    .split("module ac_history_slot_issue_providers_nested_mailbox (", 1)[1]
    .split("endmodule", 1)[0]
)
for cell in ("valid_cell", "payload_cell"):
    assert rtl_nested.count("  ac_history_slot_issue_" + cell + "_" + cell) == 1
for port in ("pyc_7079635f636c6b", "pyc_7079635f727374"):
    assert rtl_nested.count(f".{port}({port})") == 2
providers_interface = published_interface("providers")
line = next(
    text for text in providers_interface.read_text().splitlines()
    if "ac.source.module.import @history_slot_issue.providers.nested_mailbox(" in text
    and 'ac.declaration_role = "definition"' in text
)
assert 'input_names = ["incoming_available", "incoming_head", "outgoing_space"]' in line
# Use generated ABI pins and active state owners. The Source ACIR contract contains
# only the authored ports. HWIR supplies and propagates the domain.
mailbox = gate / "mailbox_original_body"
ports = json.loads((mailbox / "cpp/ports.json").read_text())
assert ports["domains"] == {"clock": 0, "reset": 1}, ports
assert [(item["name"], item["width"]) for item in ports["inputs"]] == [
    ("pyc_clk", 1), ("pyc_rst", 1)
], ports
domain_names = [port["wire"] for port in ports["inputs"]]
for path, authored in (
    *((rtl / (name + ".v"), ["en", "d"]) for name in owners),
    (rtl / "providers.v", ["incoming_available", "incoming_head", "outgoing_space"]),
):
    module_source = rtl_nested if path.name == "providers.v" else path.read_text()
    header = module_source.split(");", 1)[0]
    actual_inputs = re.findall(r"^ +input wire [^\n]+? (\w+),?$", header, re.MULTILINE)
    expected_inputs = [*authored, *domain_names]
    assert actual_inputs[:len(expected_inputs)] == expected_inputs, (
        path, actual_inputs, expected_inputs
    )
system_header = (cpp / "systems.hpp").read_text()
for suffix, port in zip(("clk", "rst"), ports["inputs"], strict=True):
    for cell, child in children:
        actual = f"this->pyc_instance_right->{child}->pyc_instance_q_"
        assert (
            f"{actual}{suffix}.element(pyc_pin) = this->{port['wire']}.element(pyc_pin)"
            in system_header
        ), (cell, port)
        assert f"{actual}state->work(" in system_header, cell
        assert f".{suffix}({port['wire']})" in (rtl / (cell + ".v")).read_text(), cell
for name in ("payload_types", "valid_cell", "payload_cell", "providers", "systems"):
    file = fixture / (name + ".py")
    assert not re.search(r"\bpyc_(clk|rst)\b", file.read_text()), file
output = {
    "public_observations": records,
    "nested_physical_owners": owners,
    "nested_children": children,
    "compiler_domain_propagation": True,
    "generated_domain_inputs": ports["inputs"],
    "nested_interface_sha256": sha(providers_interface),
    "root_active_cpp_sha256": sha(cpp / "systems.hpp"),
    "nested_rtl_sha256": sha(rtl / "providers.v"),
    "structured_gfir_sha256": sha(mailbox / "structured-gfir/design.gfir.mlir"),
    "authored_hidden_pins": False,
    "vectors_sha256": sha(vectors),
    "audit_script_sha256": sha(Path(__file__)),
}
(gate / "public-observations-and-nested-owner-proof.json").write_text(
    json.dumps(output, indent=2) + "\n"
)
print("public log and nested physical owner proof passed", len(records))
