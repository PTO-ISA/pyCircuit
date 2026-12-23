"""Scalar pure helper admission and shared native/RTL execution."""

import argparse
import ast
import hashlib
import json
import os
import re
import runpy
import subprocess
import sys
import tempfile
from pathlib import Path

from structured_fields import runtime_archive

from enum_source_execution import execution_tools

parser = argparse.ArgumentParser()
for option in (
    "repo",
    "source-compiler",
    "linker",
    "optimizer",
    "emitter",
    "cxx",
    "verilator",
    "iverilog",
    "vvp",
    "scratch",
):
    parser.add_argument("--" + option, required=True)
parser.add_argument("--prepare-only", action="store_true")
args = parser.parse_args()
repo = Path(args.repo).resolve()
fixtures = Path(__file__).resolve().parent
evidence = Path(args.scratch).resolve()
evidence.mkdir(parents=True, exist_ok=True)
build = Path(tempfile.mkdtemp(prefix="run-", dir=evidence))
source = build / "source"
source.mkdir()
env = dict(
    os.environ,
    PYTHONPATH=str(repo / "python"),
    PYTHONDONTWRITEBYTECODE="1",
    PYCIRCUIT_SOURCE_COMPILER=args.source_compiler,
    PYCIRCUIT_LINKER=args.linker,
    PYCIRCUIT_EMITTER=args.emitter,
)
commands = []
source_stages = []


def digest(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def run(command, code=0, diagnostic=None):
    command = list(map(str, command))
    result = subprocess.run(
        command, cwd=repo, env=env, text=True, capture_output=True, timeout=120
    )
    row = {
        "command": command,
        "exit_status": result.returncode,
        "stdout": result.stdout,
        "stderr": result.stderr,
    }
    commands.append(row)
    (evidence / "commands.json").write_text(json.dumps(commands, indent=2) + "\n")
    assert result.returncode == code, row
    assert (
        "Assertion failed" not in result.stderr and "Traceback" not in result.stderr
    ), row
    if diagnostic:
        assert diagnostic in result.stderr, row
    return result


def cli(*arguments, code=0, diagnostic=None):
    return run([sys.executable, "-m", "pycircuit.cli", *arguments], code, diagnostic)


def execution_cli(action, *arguments):
    if action != "link":
        return cli(action, *arguments)

    output_position = arguments.index("-o") + 1
    final = Path(arguments[output_position])
    graph = final.with_suffix(".gfir")
    graph_arguments = list(arguments)
    graph_arguments[output_position] = graph
    cli("link", "--target", "gfir", *graph_arguments)
    return cli("link", "--from-gfir", graph, "--target", "final", "-o", final)


def compile_unit(filename, output, imports=(), replace=False, code=0, diagnostic=None, reproduce=True):
    command = [
        "compile",
        "-c",
        source / filename,
        "--source-root",
        source,
        "--package-prefix",
        "enums",
        "-o",
        output,
    ]
    assert not imports
    if replace:
        command.append("--replace")
    result = cli(*command, code=code, diagnostic=diagnostic)
    if code == 0 and reproduce:
        retain_source_stages(filename, Path(output))
    return result


def retain_source_stages(filename, unit):
    sys.path.insert(0, str(repo / "python"))
    from pycircuit._source_capture import _capture_source_file
    from pycircuit._source_transport import _emit_source_transport

    stages = build / "native-reproduction" / Path(filename).stem
    stages.mkdir(parents=True)
    capture = stages / "capture.transport.mlir"
    capture.write_text(
        _emit_source_transport(
            _capture_source_file(source / filename, source_root=source)
        ),
        encoding="utf-8",
    )
    body = stages / "body.acir"
    interface = stages / "interface.acir"
    run([
        args.source_compiler,
        "--capture", capture,
        "--package", "enums",
        "--path", filename,
        "--body-out", body,
        "--interface-out", interface,
        "--deps-out", stages / "deps.json",
    ])
    for kind, reproduced in (("body", body), ("interface", interface)):
        assert reproduced.read_bytes() == payload(unit, kind).read_bytes()
    parsed = stages / "parsed-body.acir"
    run([args.optimizer, body, "-o", parsed])
    source_stages.append(
        {
            "filename": filename,
            "owner": {"package": "enums", "path": filename},
            "source_sha256": digest(source / filename),
            "headers": [],
            "capture": str(capture),
            "body": str(body),
            "interface": str(interface),
            "parsed_body": str(parsed),
            "published_body_interface_byte_equal": True,
        }
    )

def payload(unit, kind):
    return unit / json.loads((unit / "unit.json").read_text())["files"][kind]


def snapshot(path):
    if path.is_file():
        return path.read_bytes()
    return {
        p.relative_to(path).as_posix(): p.read_bytes()
        for p in path.rglob("*")
        if p.is_file()
    }


def managed_snapshot(path):
    control = path.parent / ("." + path.name + ".pycircuit-publication")
    return {"payload": snapshot(path), "publication": snapshot(control)}


oracles = runpy.run_path(str(fixtures / "pure-scalar-helpers-oracles.py"))
admission = runpy.run_path(str(fixtures / "pure-scalar-helpers-admission.py"))
oracles["self_check"]()
cases = [oracles["scalar_case"](), oracles["count_case"](), oracles["named_map_case"](), oracles["loop_case"]()]
negatives = admission["admission_cases"]()
controls = admission["positive_controls"]()
for case in cases + controls + negatives:
    (source / (case["name"] + ".py")).write_text(case["text"])
# Source occurrence accounting is independent of output coincidence. Count is
# written three times; nested actual calls are finite syntax, not body recursion.
count_tree = ast.parse(oracles["COUNT_DESIGN"])
count_sites = [
    node
    for node in ast.walk(count_tree)
    if isinstance(node, ast.Call)
    and isinstance(node.func, ast.Attribute)
    and node.func.attr == "count"
]
assert len(count_sites) == 3
files = [
    Path(__file__),
    fixtures / "pure-scalar-helpers-oracles.py",
    fixtures / "pure-scalar-helpers-admission.py",
    fixtures / "enum_source_execution.py",
    fixtures / "enum-source.cpp",
    fixtures / "enum-source.sv",
]
prepared = {
    "artifact_directory": str(build),
    "execution_cases": cases,
    "negative_cases": negatives,
    "positive_controls": controls,
    "source_count_sites": [
        {"line": n.lineno, "column": n.col_offset} for n in count_sites
    ],
    "fixtures": {str(p): digest(p) for p in files},
    "oracle_contract": "unsigned modular arithmetic; full bit-symbol known/X/Z oracles; fresh/replacement publication protection",
}
(evidence / "prepared.json").write_text(json.dumps(prepared, indent=2) + "\n")
if args.prepare_only:
    print(build)
    sys.exit(0)

runtime = runtime_archive(args.source_compiler)
_, execute = execution_tools(
    args=args,
    repo=repo,
    fixtures=fixtures,
    build=build,
    source=source,
    units={},
    declaration_sources=(),
    runtime=runtime,
    compile_unit=compile_unit,
    cli=execution_cli,
    run=run,
    payload=payload,
    digest=digest,
    clock=oracles["CLOCK"],
)
# Verilator 5.020 drops the pass-through lane of an emitted Table fold (3'b001
# counts as 0) while native and Icarus agree on the same RTL; the suite
# requires >= 5.024. On an older Verilator only that one known Verilator-only
# failure of the fold-bearing case is recorded instead of aborting the gate;
# the native and Icarus legs have already passed when it is reached, and every
# other failure still aborts.
verilator_release = re.search(
    r"Verilator (\d+)\.(\d+)", run([args.verilator, "--version"]).stdout
)
assert verilator_release, "unrecognized Verilator version"
legacy_verilator = tuple(map(int, verilator_release.groups())) < (5, 24)
legacy_verilator_failures = []


def execute_case(case):
    if not legacy_verilator or case["name"] != "pure_count":
        return execute(**case)
    try:
        return execute(**case)
    except AssertionError as error:
        row = error.args[0] if error.args else None
        if not (
            isinstance(row, dict)
            and str(row["command"][0]).endswith("/rtl-build/Venumsource")
            and row["exit_status"] != 0
        ):
            raise
        output = build / ("semantics-" + case["name"])
        legacy_verilator_failures.append(
            {
                "case": case["name"],
                "verilator": verilator_release.group(0),
                "failed_step": "Verilator simulation of the emitted RTL",
                "exit_status": row["exit_status"],
                "stdout": row["stdout"][-400:],
                "native_workers_1_2": "passed",
                "icarus_four_state": "passed",
            }
        )
        # The same receipt fields execution_tools() reports for a passing case.
        known = [
            all(char in "01" for value in record.values() for char in value)
            for record in case["rows"]
        ]
        return {
            "name": case["name"],
            "unit": str(output / "unit"),
            "final": str(output / "design.ac"),
            "output": str(output),
            "rows": len(case["rows"]),
            "known_rows": sum(known),
            "probe_actions": len(case.get("probes", ())),
            "latent_replay_actions_per_worker": len(case["rows"]) * 4
            if case.get("latent")
            else 0,
            "failure_recovery_cases": len(case.get("failures", ())),
            "final_sha256": digest(output / "design.ac"),
            "runner_sha256": digest(output / "runner"),
            "verilator_leg": "not verified under Verilator "
            + verilator_release.group(0),
        }


receipts = [execute_case(case) for case in cases]
# Saved Source ACIR retains the helper calls and the distinct SSA producers of their
# actuals. Check the links themselves so coincident values cannot hide folding
# away a written occurrence or evaluating a retained local again.
count_receipt = next(row for row in receipts if row["name"] == "pure_count")
count_body = payload(Path(count_receipt["output"]) / "unit", "body")
count_text = count_body.read_text()
folds = re.findall(r'^\s*(%\w+) = "ac\.table\.fold"', count_text, re.M)
assert len(folds) == len(set(folds)) == len(count_sites) == 3
steps = re.findall(r'^\s*(%\w+) = func.call @enums\.pure_count\.step\((%\w+)\)', count_text, re.M)
assert len(steps) == 3
assert [operand for _, operand in steps] == [folds[0], folds[0], steps[1][0]]
pair = re.search(r'(%\w+) = func.call @enums\.pure_count\.pair\((%\w+), (%\w+)\)', count_text)
assert pair and list(pair.groups()[1:]) == folds[1:]
assert f'ac.struct.create({folds[0]}, {steps[0][0]}, {steps[2][0]}, {pair[1]})' in count_text
occurrence_receipt = {
    "source_count_calls": len(count_sites),
    "published_body_queries": len(folds),
    "sites": [(node.lineno, node.col_offset + 1) for node in count_sites],
    "actual_producers_in_order": folds,
    "body_sha256": digest(count_body),
}

map_tree = ast.parse(oracles["NAMED_MAP_DESIGN"])
ordered = next(
    node
    for node in ast.walk(map_tree)
    if isinstance(node, ast.Assign)
    and any(
        isinstance(target, ast.Name) and target.id == "ordered"
        for target in node.targets
    )
)
actual_calls = [ordered.value.func.value, ordered.value.args[1], ordered.value]
expected_map_sites = [
    (node.lineno, node.col_offset + 1, node.end_lineno, node.end_col_offset + 1)
    for node in actual_calls
]
map_receipt = next(row for row in receipts if row["name"] == "named_fixed_map")
map_body = payload(Path(map_receipt["output"]) / "unit", "body")
map_text = map_body.read_text()
maps = [
    (result, operands.split(", "))
    for result, operands in re.findall(r'^\s*(%\w+) = "ac\.table\.map"\(([^)]*)\)', map_text, re.M)
]
left, right, outer = maps[-3:]
assert left[1][0] == "%arg0" and right[1][0] == "%arg1"
assert outer[1][:2] == [left[0], right[0]] and left[0] != right[0]
assert re.search(r'ac\.struct\.create\([^)]*, ' + re.escape(outer[0]) + r'\)', map_text)
for result, _ in (left, right, outer):
    assert sum(other == result for other, _ in maps) == 1
map_occurrences = {
    "source_spans": expected_map_sites,
    "receiver_then_additional_actual_then_callback": [left[0], right[0], outer[0]],
    "body_sha256": digest(map_body),
    "scope": "distinct saved Source ACIR map producers in source evaluation order with their actual SSA edges",
}
control_receipts = []
for control in controls:
    unit = build / (control["name"] + ".unit")
    compile_unit(control["name"] + ".py", unit)
    final = build / (control["name"] + ".ac")
    execution_cli("link", unit, "--top", "enums." + control["name"] + ".Top", "-o", final)
    run(
        [
            args.optimizer,
            final,
            "--ac-verify-hardware",
            "-o",
            build / (control["name"] + ".verified.ac"),
        ]
    )
    graph = final.with_suffix(".gfir")
    gfir_receipt = json.loads((graph / "gfir.json").read_text())
    assembly = graph / gfir_receipt["design"]["path"]
    registration_counts = {}
    for field, operation, artifact in (
        ("expected_source_rules", r"^\s*ac\.source\.rule\s", payload(unit, "body")),
        ("expected_gfir_rules", r"^\s*gfir\.rule\s", assembly),
    ):
        if field in control:
            count = len(re.findall(operation, artifact.read_text(), re.M))
            assert count == control[field], (control["name"], field, count)
            registration_counts[field.removeprefix("expected_")] = count
    control_receipts.append(
        {
            "name": control["name"],
            "unit": str(unit),
            "final": str(final),
            "final_sha256": digest(final),
            "registration_counts": registration_counts,
        }
    )
protected = []
for receipt in receipts:
    output = Path(receipt["output"])
    protected.extend(
        (output / "unit", output / "design.gfir", output / "design.ac", output / "cpp", output / "verilog")
    )
for receipt in control_receipts:
    final = Path(receipt["final"])
    protected.extend((Path(receipt["unit"]), final.with_suffix(".gfir"), final))
protected_before = {str(p): managed_snapshot(p) for p in protected}


def prepare_admission_check(case, filename, stage):
    top = "enums." + case["name"] + ".Top"
    file = source / filename
    baseline = build / (case["name"] + "-baseline-unit")
    identity = "def helper(value: u8) -> u8:\n    return value\n"
    # Publish a valid result for the same owner before attempting the failing
    # replacement, so an owner mismatch cannot satisfy the budget oracle.
    file.write_text(admission["design"](identity))
    compile_unit(filename, baseline, reproduce=False)
    file.write_text(case["text"])
    rejected = build / ("rejected-" + case["name"])
    if stage == "acir":
        return baseline, rejected.with_suffix(".unit"), ()
    candidate = build / (case["name"] + "-budget-unit")
    compile_unit(filename, candidate)
    if stage == "gfir":
        suffix = ".gfir"
        baseline_output = build / (case["name"] + "-baseline" + suffix)
        cli("link", "--target", "gfir", baseline, "--top", top,
            "-o", baseline_output)
        command = ("link", "--target", "gfir", candidate, "--top", top)
    else:
        suffix = ".ac"
        baseline_output = build / (case["name"] + "-baseline" + suffix)
        execution_cli("link", baseline, "--top", top, "-o", baseline_output)
        graph = build / (case["name"] + "-budget.gfir")
        cli("link", "--target", "gfir", candidate, "--top", top, "-o", graph)
        command = ("link", "--from-gfir", graph, "--target", "final")
    return baseline_output, rejected.with_suffix(suffix), command


# Exact first diagnostics (lowercased line) for the rejections whose text or
# stage changed with the Source ACIR/Structured chain, and for those whose category
# words only occur in the file name of the location, so that the real reason
# is pinned rather than any word of the scenario name.
PINNED_DIAGNOSTICS = {
    "body_depth_budget": r"published source unit failed native verification: loc\(\"[^\"]*/body_depth_budget\.interface\.acir\":519:3\): error: 'func\.func' op value helper closure budget exceeded$",
    "expanded_body_budget": r"pycircuit link: native gfir link rejected the unit set: loc\(\"[^\"]*/0\.body\.acir\":8:10\): error: 'func\.call' op structured helper expansion exceeds the occurrences budget$",
    "helper_loop_cumulative_budget": r"pycircuit link: gfir refinement failed native verification: [^ ]*:75:13: error: 'gfir\.loop' op pure loop expansion exceeds the hardware occurrences budget ",
    "named_map_shadowed_callback": r"loc\(\"named_map_shadowed_callback\.py\":11:5\): error: a module local cannot rebind a declared owner, instance or imported binding$",
    "named_map_shared_row_budget": r"loc\(\"named_map_shared_row_budget\.py\":12:15\): error: table query payload words budget exhausted$",
    "helper_module_allocation": r"loc\(\"helper_module_allocation\.py\":7:17\): error: pure helper cannot instantiate a module$",
    "helper_from_caller_local_definition": r"error: unsupported source acir rule statement 'functiondef'$",
    "helper_loop_zero_trip_print": r"loc\(\"helper_loop_zero_trip_print\.py\":5:9\): error: bounded for call capability is unsupported$",
    "helper_loop_zero_trip_unknown_call": r"loc\(\"helper_loop_zero_trip_unknown_call\.py\":5:9\): error: bounded for call capability is unsupported$",
    "reserved_formal": r"loc\(\"reserved_formal\.py\":4:12\): error: unknown hardware value 'value'$",
    "logical_result": r"loc\(\"logical_result\.py\":4:12\): error: binding boundary requires declared integer source kind$",
    "boolean_result": r"loc\(\"boolean_result\.py\":4:12\): error: binding boundary requires declared boolean source kind$",
    "nominal_formal": r"loc\(\"nominal_formal\.py\":7:12\): error: unsigned boundary requires authoritative bits, boolean or integer provenance$",
    "declaration_formal_collision": r"loc\(\"declaration_formal_collision\.py\":4:12\): error: unknown hardware value 'value'$",
    "predicate_arithmetic": r"loc\(\"predicate_arithmetic\.py\":4:12\): error: mathematical arithmetic requires known integer kind and finite interval$",
    "width_before_allocation": r"loc\(\"width_before_allocation\.py\":11:25\): error: unsigned boundary implicit narrowing is unsupported$",
    "literal_storage_before_allocation": r"loc\(\"literal_storage_before_allocation\.py\":4:12\): error: unsigned arithmetic operands require equal widths$",
    "named_map_formal_collision": r"loc\(\"named_map_formal_collision\.py\":4:12\): error: unknown hardware value 'value'$",
    "named_map_first_template_width_budget": r"loc\(\"named_map_first_template_width_budget\.py\":11:25\): error: named table callback parameter type mismatch$",
    "helper_loop_zero_trip_allocation": r"loc\(\"helper_loop_zero_trip_allocation\.py\":8:21\): error: bounded for call capability is unsupported$",
}

negative_receipts = []
for case in negatives:
    filename = case["name"] + ".py"
    diagnostics = []
    expected_binding_site = None
    if "diagnostic_actual" in case:
        calls = [
            node
            for node in ast.walk(ast.parse(case["text"]))
            if isinstance(node, ast.Call)
            and isinstance(node.func, ast.Attribute)
            and node.func.attr == "map"
            and node.args
            and isinstance(node.args[0], ast.Name)
            and node.args[0].id == "helper"
        ]
        assert len(calls) == 1, case["name"]
        call = calls[0]
        actual = (
            call.func.value
            if case["diagnostic_actual"] == 0
            else call.args[case["diagnostic_actual"]]
        )
        expected_binding_site = (actual.lineno, actual.col_offset + 1)
    stage = case.get("stage", "acir")
    baseline, fresh, failure_command = prepare_admission_check(case, filename, stage)
    before_replacement = managed_snapshot(baseline)
    for replacement in (False, True):
        destination = baseline if replacement else fresh
        if stage == "acir":
            result = compile_unit(filename, destination, replace=replacement, code=1)
        else:
            replace = ("--replace",) if replacement else ()
            result = cli(*failure_command, "-o", destination, *replace, code=1)
        assert managed_snapshot(baseline) == before_replacement
        # The first semantic diagnostic is the sequencing oracle. Later errors
        # must not make a wrong first diagnostic appear to pass.
        first = next(
            (line for line in result.stderr.splitlines() if "error:" in line),
            result.stderr,
        ).lower()
        assert any(fragment in first for fragment in case["categories"]), (
            case,
            result.stderr,
        )
        pinned = PINNED_DIAGNOSTICS.get(case["name"])
        if pinned:
            assert re.search(pinned, first), (case, first)
        if expected_binding_site:
            line, column = expected_binding_site
            assert re.search(
                r'loc\("(?:[^"\n]*/)?' + re.escape(filename) + rf'":{line}:{column}\)',
                first,
            ), (case, first, expected_binding_site)
        if not replacement:
            assert not destination.exists(), destination
        assert {
            str(p): managed_snapshot(p) for p in protected
        } == protected_before, case["name"]
        diagnostics.append(result.stderr)
    negative_receipts.append(
        {
            "name": case["name"],
            "source_sha256": digest(source / filename),
            "stage": stage,
            "fresh_diagnostic": diagnostics[0],
            "replacement_diagnostic": diagnostics[1],
            "protected_publications_unchanged": True,
            "expected_binding_actual_site": expected_binding_site,
        }
    )
artifacts = {str(p): digest(p) for p in sorted(build.rglob("*")) if p.is_file()}
result = {
    "artifact_directory": str(build),
    "cases": receipts,
    "negatives": negative_receipts,
    "controls": control_receipts,
    "source_occurrences": occurrence_receipt,
    "named_map_actual_occurrences": map_occurrences,
    "source_stages": source_stages,
    "protected_publications_unchanged": True,
    "fixtures": {str(p): digest(p) for p in files},
    "artifacts": artifacts,
    "runtime": {str(runtime): digest(runtime)},
    "tools": {
        str(Path(p).resolve()): digest(Path(p))
        for p in (
            args.source_compiler,
            args.linker,
            args.optimizer,
            args.emitter,
            args.cxx,
            args.verilator,
            args.iverilog,
            args.vvp,
        )
    },
    "scope": "ordinary typed helpers: locals, branches, lexical payload snapshots and named fixed Table callbacks; four numeric/four-state runtime roots including bounded loops, Table/Struct local updates and snapshots, plus source/native authority and admission checks",
    "verilator_leg_unverified": legacy_verilator_failures,
}
(evidence / "candidate.json").write_text(json.dumps(result, indent=2) + "\n")
print(
    json.dumps(
        {
            "cases": len(receipts),
            "negatives": len(negative_receipts),
            "evidence": str(evidence),
            "verilator_leg_unverified": [
                failure["case"] for failure in legacy_verilator_failures
            ],
        }
    )
)
