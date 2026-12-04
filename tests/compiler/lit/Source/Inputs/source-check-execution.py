"""Native development gates on real source-linked/common-IR generated DUTs."""

import argparse
import ast
import hashlib
import importlib.util
import json
import os
import re
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path


def digest(path):
    return hashlib.sha256(Path(path).read_bytes()).hexdigest()


def decode(value):
    return "" if value == "-" else bytes.fromhex(value).decode()


def inverse(value):
    return "1" if value == "0" else "0" if value == "1" else "x"


def conjunction(a, b):
    return "0" if "0" in (a, b) else "1" if a == b == "1" else "x"


def authenticate_check_metadata(manifest, expected):
    """Keep source assertions exact while authenticating compiler controls."""
    checks = manifest["checks"]
    assert [check["ordinal"] for check in checks] == list(range(len(checks)))
    assert all(check["kind"] in {"assert", "guard_known"} for check in checks)
    groups = {}
    for check in checks:
        key = (check["owner"], json.dumps(check["id"]["registration"], sort_keys=True))
        groups.setdefault(key, []).append(check)
    seen = set()
    for group in groups.values():
        controls = [check for check in group if check["kind"] == "guard_known"]
        authored = [check for check in group if check["kind"] == "assert"]
        assert group == controls + authored, group
        assert [check["id"]["obligation"] for check in controls] == list(
            range(len(controls))
        )
        templates = [
            entry
            for entry in expected
            if entry["id"]["registration"] == group[0]["id"]["registration"]
        ]
        assert templates, group
        for control in controls:
            assert any(
                control["id"]["check"] == site["check"]
                and control["location"] in site["locations"]
                for entry in templates
                for site in entry.get("compiler_sites", [])
            ), control
        matched = set()
        for check in authored:
            matches = [
                index
                for index, entry in enumerate(expected)
                if check["id"]["registration"] == entry["id"]["registration"]
                and check["id"]["check"] == entry["id"]["check"]
                and ("authored_ordinal" in entry or check["id"] == entry["id"])
                and check["location"] == entry["location"]
            ]
            assert len(matches) == 1, check
            index = matches[0]
            assert index not in matched, check
            matched.add(index)
            seen.add(index)
            entry = expected[index]
            if "authored_ordinal" in entry:
                obligation = len(controls) + entry["authored_ordinal"]
                assert entry.setdefault("resolved_obligation", obligation) == obligation
                entry["id"]["obligation"] = obligation
            assert check["id"] == entry["id"], check
            if "reset_input" in entry:
                assert check["reset"] == {
                    "physical": True,
                    "owner": check["owner"],
                    "input": entry["reset_input"],
                }, check
        assert len(matched) == len(templates), (group, templates)
    assert seen == set(range(len(expected))), (seen, expected)
    return [check for check in checks if check["kind"] == "assert"]


def main():
    parser = argparse.ArgumentParser()
    for name in ("repo", "source-compiler", "linker", "optimizer", "cxx", "scratch"):
        parser.add_argument("--" + name, required=True)
    parser.add_argument("--phase", choices=("prepare", "verify"), required=True)
    args = parser.parse_args()
    repo, evidence = Path(args.repo).resolve(), Path(args.scratch).resolve()
    evidence.mkdir(parents=True, exist_ok=True)
    fixtures = Path(__file__).resolve().parent / "source_check_execution"
    prepared_path = evidence / "prepared.json"
    if args.phase == "prepare":
        assert (
            not prepared_path.exists()
        ), "preparation cannot overwrite an existing receipt"
        root = Path(tempfile.mkdtemp(prefix="native-checks-", dir=evidence))
        source, units = root / "source", root / "units"
        source.mkdir()
        units.mkdir()
        for path in fixtures.glob("*.py"):
            shutil.copyfile(path, source / path.name)
    else:
        prepared = json.loads(prepared_path.read_text())
        root = Path(prepared["artifact_directory"])
        source, units = root / "source", root / "units"
    env = dict(
        os.environ,
        PYTHONPATH=str(repo / "python"),
        PYTHONDONTWRITEBYTECODE="1",
        PYCIRCUIT_SOURCE_COMPILER=args.source_compiler,
        PYCIRCUIT_LINKER=args.linker,
        PYCIRCUIT_OPT=args.optimizer,
    )
    commands_path = evidence / "commands.json"
    commands = json.loads(commands_path.read_text()) if args.phase == "verify" else []
    products, completion_variants = [], []
    spec = importlib.util.spec_from_file_location(
        "source_check_oracles", Path(__file__).with_name("source-checks.py")
    )
    oracles = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(oracles)
    runtime_root = Path(args.source_compiler).resolve().parent.parent
    runtime = next(
        path
        for path in (
            runtime_root / "runtime/libpyc6_runtime.a",
            runtime_root / "lib/libpyc6_runtime.a",
            runtime_root / "lib64/libpyc6_runtime.a",
        )
        if path.is_file()
    )

    def run(command):
        command = list(map(str, command))
        result = subprocess.run(
            command, cwd=repo, env=env, text=True, capture_output=True, timeout=90
        )
        row = {
            "command": command,
            "exit_status": result.returncode,
            "stdout": result.stdout,
            "stderr": result.stderr,
        }
        commands.append(row)
        (evidence / "commands.json").write_text(json.dumps(commands, indent=2) + "\n")
        assert result.returncode == 0, row
        assert (
            "Traceback" not in result.stderr and "Assertion failed" not in result.stderr
        ), row
        return result

    def cli(*arguments):
        return run([sys.executable, "-m", "pycircuit.cli", *arguments])

    def compile_unit(name, imports=()):
        unit = units / name
        command = [
            "compile",
            "--ir",
            "sac",
            "-c",
            source / (name + ".py"),
            "--source-root",
            source,
            "--package-prefix",
            "execution",
            "-o",
            unit,
        ]
        for imported in imports:
            command.extend(("-I", imported))
        cli(*command)
        return unit

    def link_saved(name, top, *imports):
        graph = root / (name + ".gfir")
        final = root / (name + ".ac")
        cli(
            "link",
            "--ir",
            "structured",
            "--target",
            "gfir",
            *imports,
            "--top",
            top,
            "-o",
            graph,
        )
        cli("link", "--from-gfir", graph, "--target", "final", "-o", final)
        return final

    def occurrence(definition, path):
        parts = [
            (
                {"kind": "index", "value": component}
                if isinstance(component, int)
                else {"kind": "field", "name": component}
            )
            for component in path
        ]
        return {"site": {"definition": definition, "ast_path": parts}, "expansion": []}

    def source_span(path, node):
        return {
            "path": path.name,
            "line": node.lineno,
            "column": node.col_offset + 1,
            "end_line": node.end_lineno,
            "end_column": node.end_col_offset + 1,
        }

    def ordered_occurrence(identity, field):
        definition, path = oracles.occurrence(oracles.attribute(identity, field))
        assert len(path) == 2 and path[0] == "ordered", identity
        return occurrence(definition, path)

    def terminal_span(check):
        location = oracles.attribute(check, "location")
        span = {
            name: int(number)
            for name, number in re.findall(r"(\w+) = (\d+) : i64", location)
        }
        span["path"] = re.search(r'path = "([^"]+)"', location)[1]
        return span

    def source_metadata(name, module_name, final):
        # Source sites certify the original spans. Check IDs refer to ordered
        # HWIR positions, which are bound to the verified terminal checks.
        path = fixtures / (name + ".py")
        syntax = ast.parse(path.read_text())
        nodes = list(oracles.ast_paths(syntax))
        functions = {
            node.name: node for node, _ in nodes if isinstance(node, ast.FunctionDef)
        }
        owner = functions[module_name]
        symbol = "execution." + name + "." + module_name
        text = final.read_text()
        ir_lines = text.splitlines()
        registered_sites = oracles.authored_sites(text, symbol, "ac.rule")
        assertion_sites = oracles.authored_sites(text, symbol, "ac.expect")
        expected = []

        def is_rule(function):
            return any(
                (isinstance(decorator, ast.Name) and decorator.id == "rule")
                or (isinstance(decorator, ast.Attribute) and decorator.attr == "rule")
                for decorator in function.decorator_list
            )

        registrations = []
        for node, registration in nodes:
            if (
                isinstance(node, ast.FunctionDef)
                and node in owner.body
                and is_rule(node)
            ):
                registrations.append((node, node, registration))
            elif (
                isinstance(node, ast.Call)
                and isinstance(node.func, ast.Name)
                and node in set(ast.walk(owner))
                and node.func.id in functions
            ):
                rule = functions[node.func.id]
                if rule in syntax.body and is_rule(rule):
                    registrations.append((rule, node, registration))
        for rule, registration, path_to_call in registrations:
            assert registered_sites[path_to_call] == (
                (registration.lineno, registration.col_offset + 1),
                rule.name,
            )
            materialized = [
                oracles.occurrence(oracles.attribute(line, "occurrence"))
                for line in ir_lines
                if '"ac.rule"(' in line and f'name = "{rule.name}"' in line
            ]
            paths = [site for definition, site in materialized if definition == symbol]
            assert len(paths) == 1 and paths[0][0] == "ordered"
            rule_id = occurrence(symbol, paths[0])
            terminals = []
            for check in ir_lines:
                if '"ac.expect"(' not in check:
                    continue
                identity = oracles.attribute(check, "ac.check_id")
                if ordered_occurrence(identity, "registration") != rule_id:
                    continue
                check_id = ordered_occurrence(identity, "check")
                ordinal = int(re.search(r"obligation = (\d+) : i64", identity)[1])
                terminals.append((check, check_id, ordinal, terminal_span(check)))
            rule_nodes = set(ast.walk(rule))
            condition_spans = [
                source_span(path, node.test)
                for node, _ in nodes
                if isinstance(node, ast.If) and node in rule_nodes
            ]
            controls = [row for row in terminals if 'kind = "guard_known"' in row[0]]
            assert [row[2] for row in controls] == list(range(1 + len(condition_spans)))
            # The first compiler check protects callable entry. Its identity
            # matches the registration; remaining controls identify real If
            # tests and must preserve their independently computed AST spans.
            assert controls[0][1] == rule_id and controls[0][3]["path"] == path.name
            assert [row[3] for row in controls[1:]] == condition_spans
            compiler_sites = [
                {"check": check_id, "locations": [location]}
                for _, check_id, _, location in controls
            ]
            assertions = [row for row in terminals if 'kind = "assert"' in row[0]]
            authored_ordinal = 0
            for check, site in nodes:
                if not isinstance(check, ast.Assert) or check not in rule_nodes:
                    continue
                location = source_span(path, check)
                assert assertion_sites[site][0] == (
                    location["line"],
                    location["column"],
                    location["end_line"],
                    location["end_column"],
                )
                _, check_id, ordinal, span = assertions[authored_ordinal]
                assert span == location
                assert ordinal == len(controls) + authored_ordinal
                identity = {
                    "registration": rule_id,
                    "check": check_id,
                    "obligation": ordinal,
                }
                expected.append(
                    {
                        "id": identity,
                        "location": location,
                        "authored_ordinal": authored_ordinal,
                        "reset_input": len(owner.args.args) + 1,
                        "compiler_sites": compiler_sites,
                        "message": (
                            check.msg.value
                            if check.msg
                            else "source assert check failed"
                        ),
                    }
                )
                authored_ordinal += 1
            assert authored_ordinal == len(assertions)
        assert expected, name
        return expected

    def fixed_metadata(definition, filename, obligation=0, expansion=None):
        registration = occurrence(definition, (7,))
        check = occurrence(definition, (13,))
        if expansion:
            check["expansion"] = expansion
        return {
            "id": {
                "registration": registration,
                "check": check,
                "obligation": obligation,
            },
            "location": {
                "path": filename,
                "line": 1,
                "column": 1,
                "end_line": 1,
                "end_column": 2,
            },
        }

    if args.phase == "prepare":
        source_cases = []
        for name in ("matrix", "snapshots"):
            unit = compile_unit(name)
            final = link_saved(name, "execution." + name + ".Top", unit)
            source_cases.append((name, final, [source_metadata(name, "Top", final)]))
        guard = compile_unit("guard")
        cell = compile_unit("cell", [guard])
        # Parent consumes authoritative interfaces after both provider sources vanish.
        (source / "guard.py").unlink()
        (source / "cell.py").unlink()
        hierarchy = compile_unit("hierarchy", [guard, cell])
        final = link_saved(
            "hierarchy", "execution.hierarchy.Top", guard, cell, hierarchy
        )
        source_cases.append(
            (
                "hierarchy",
                final,
                [
                    source_metadata("cell", "Cell", final),
                    source_metadata("guard", "Guard", final),
                ],
            )
        )

        frames = [
            {
                "kind": "iteration",
                "site": occurrence("execution.collections.Ordinary", (19,))["site"],
                "ordinal": 4,
                "value": {
                    "kind": "integer",
                    "value": "-170141183460469231731687303715884105733",
                },
            }
        ]
        family = fixed_metadata("execution.collections.Child", "collections.py")
        family["message"] = "family"
        ordinary = fixed_metadata(
            "execution.collections.Ordinary", "collections.py", 3, frames
        )
        ordinary["message"] = 'quote" backslash\\ newline\n nul\0 tail'
        ordinary11 = fixed_metadata(
            "execution.collections.Ordinary", "collections.py", 11, frames
        )
        ordinary11["message"] = "ordinary 11"
        leaf_metadata = {
            "id": {
                "registration": occurrence("execution.leaves.Top", (40,)),
                "check": occurrence("execution.leaves.Top", (41,)),
                "obligation": 0,
            },
            "location": {
                "path": "leaves.py",
                "line": 1,
                "column": 1,
                "end_line": 1,
                "end_column": 2,
            },
            "message": "all-leaf barrier",
        }
        cases = [
            *source_cases,
            (
                "collections",
                fixtures / "collections.mlir",
                [[family, ordinary, ordinary11]],
            ),
            ("leaves", fixtures / "leaves.mlir", [[leaf_metadata]]),
            (
                "domains",
                fixtures / "domains.mlir",
                [
                    [
                        dict(
                            fixed_metadata("execution.domains.Cell", "domains.py"),
                            message="cell",
                        ),
                        dict(
                            fixed_metadata("execution.domains.Pure", "domains.py"),
                            message="grandchild",
                        ),
                    ]
                ],
            ),
        ]

        address = compile_unit("address_grants")
        address_final = link_saved(
            "address_grants", "execution.address_grants.Top", address
        )
        cases.append(
            (
                "address_grants",
                address_final,
                [source_metadata("address_grants", "Top", address_final)],
            )
        )

        prepared_path.write_text(
            json.dumps(
                {
                    "scope": "native development; GTest owns in-process prepared emission",
                    "artifact_directory": str(root),
                    "cases": [
                        {"case": name, "final": str(final), "expected_groups": groups}
                        for name, final, groups in cases
                    ],
                },
                indent=2,
            )
            + "\n"
        )
        print(
            "PREPARED: seven source-linked/common-IR cases; no DUT emitted"
        )  # noqa: T201 - standalone gate receipt
        return
    cases = [
        (entry["case"], Path(entry["final"]), entry["expected_groups"])
        for entry in prepared["cases"]
    ]
    assert [name for name, _, _ in cases] == [
        "matrix",
        "snapshots",
        "hierarchy",
        "collections",
        "leaves",
        "domains",
        "address_grants",
    ]

    def parse_rows(output):
        rows = {}
        for line in output.splitlines():
            if not line.startswith("ROW "):
                continue
            parts = line.split()
            assert len(parts) == 12, line
            label = parts[1]
            assert label not in rows, label
            rows[label] = {
                "status": int(parts[2]),
                "epoch": int(parts[3]),
                "phase": int(parts[4]),
                "code": decode(parts[5]),
                "message": decode(parts[6]),
                "instance": decode(parts[7]),
                "source": json.loads(decode(parts[8])) if parts[8] != "-" else None,
                "id": json.loads(decode(parts[9])) if parts[9] != "-" else None,
                "available": bool(int(parts[10])),
                "output": parts[11],
            }
        return rows

    def success(row, epoch=None, output=None):
        assert (
            row["status"] == 1
            and row["phase"] == 0
            and row["code"] == ""
            and row["available"]
        ), row
        if epoch is not None:
            assert row["epoch"] == epoch, row
        if output is not None:
            assert row["output"] == output, row

    def failure(row, metadata, instance, epoch=0):
        assert row["status"] == 3 and row["phase"] == 3 and not row["available"], row
        assert row["epoch"] == epoch and row["code"] == "source_check_failed", row
        assert (
            row["message"] == metadata["message"] and row["instance"] == instance
        ), row
        assert (
            row["source"] == metadata["location"] and row["id"] == metadata["id"]
        ), row

    for case_index, (name, final, expected_groups) in enumerate(cases):
        hierarchy_names = []
        if name == "hierarchy":
            path = fixtures / "hierarchy.py"
            syntax = ast.parse(path.read_text())
            sites = [
                (node, site)
                for node, site in oracles.ast_paths(syntax)
                if isinstance(node, ast.Call)
                and isinstance(node.func, ast.Name)
                and node.func.id == "Cell"
            ]
            text = final.read_text()
            definition = "execution.hierarchy.Top"
            instance_sites = oracles.authored_sites(text, definition, "ac.instance")
            instance_ids = set()
            for node, site in sites:
                coordinates, instance_name = instance_sites[site]
                assert coordinates == (node.lineno, node.col_offset + 1)
                allocations = [
                    line
                    for line in text.splitlines()
                    if "ac.instance(" in line
                    and "callee = @execution.cell.Cell" in line
                    and f'instance_name = "{instance_name}"' in line
                    and oracles.occurrence(oracles.attribute(line, "occurrence"))[0]
                    == definition
                ]
                assert len(allocations) == 1, (site, allocations)
                owner, occurrence_path = oracles.occurrence(
                    oracles.attribute(allocations[0], "occurrence")
                )
                assert owner == definition and occurrence_path[0] == "child"
                assert occurrence_path not in instance_ids
                instance_ids.add(occurrence_path)
                hierarchy_names.append(instance_name)
        generated = root / ("generated-" + name)
        emission = json.loads((generated / "native-emission.json").read_text())
        assert emission == {
            "case": name,
            "route": "in-process GTest",
            "status": "success",
        }, emission
        manifest = json.loads((generated / "native-checks.json").read_text())
        expected = [entry for group in expected_groups for entry in group]
        authored_checks = authenticate_check_metadata(manifest, expected)
        compiler_checks = [
            check for check in manifest["checks"] if check["kind"] == "guard_known"
        ]
        if name == "matrix":
            assert len(authored_checks) == 1 and authored_checks[0]["reset"] == {
                "physical": True,
                "owner": 0,
                "input": 3,
            }
        elif name == "snapshots":
            assert len(authored_checks) == 3
            assert all(
                c["reset"] == {"physical": True, "owner": 0, "input": 4}
                for c in authored_checks
            )
        elif name == "hierarchy":
            assert len(authored_checks) == 4
            assert all(c["reset"]["physical"] for c in authored_checks)
            physical_owners = {c["reset"]["owner"] for c in authored_checks}
            # Cell and its state-free Guard each have an actual sampled domain.
            assert len(physical_owners) == 4
            assert physical_owners == {c["owner"] for c in authored_checks}
        elif name == "collections":
            family, ordinary, ordinary11 = expected
            assert len(manifest["owners"]) == 8 and len(authored_checks) == 8
            for lane in range(6):
                owner = manifest["owners"][lane + 1]
                assert owner["path"][0]["coordinates"] == [lane // 3, lane % 3]
                assert authored_checks[lane]["reset"] == {
                    "physical": True,
                    "owner": lane + 1,
                    "input": 2,
                }
            assert [c["id"]["obligation"] for c in authored_checks[-2:]] == [3, 11]
            assert all(not c["reset"]["physical"] for c in authored_checks[-2:])
        elif name == "address_grants":
            assert len(authored_checks) == 2
            assert all(
                c["reset"] == {"physical": True, "owner": 0, "input": 8}
                for c in authored_checks
            )
            assert len(manifest["commits"]) >= 3 and all(
                c["kind"] == "dffe" for c in manifest["commits"]
            )
        elif name == "domains":
            assert len(authored_checks) == 4
            assert sorted(c["kind"] for c in manifest["commits"]) == ["dffe", "dffe"]
            assert len({c["reset"]["owner"] for c in authored_checks}) == 2
            assert all(
                c["reset"]["physical"] and c["reset"]["input"] == 3
                for c in authored_checks
            )
        else:
            assert sorted(c["kind"] for c in manifest["commits"]) == [
                "byte_mem",
                "dff",
                "dffe",
                "fifo",
                "fifo",
                "sync_mem",
                "sync_mem_dp",
            ]
        for control in compiler_checks:
            assert any(
                control["owner"] == check["owner"]
                and control["id"]["registration"] == check["id"]["registration"]
                and control["reset"] == check["reset"]
                for check in authored_checks
            ), control
        cpp = [generated / path for path in manifest["files"] if path.endswith(".cpp")]
        runner = root / ("runner-" + name)
        run(
            [
                args.cxx,
                "-std=c++20",
                "-O0",
                "-g",
                "-pthread",
                "-DT3_CASE=" + str(case_index),
                "-I" + str(repo / "include"),
                "-I" + str(generated),
                Path(__file__).with_suffix(".cpp"),
                *cpp,
                runtime,
                "-o",
                runner,
            ]
        )
        traces = []
        for workers in (1, 2):
            output = run([runner, workers]).stdout
            (root / (name + f"-workers-{workers}.stdout")).write_text(output)
            traces.append(output)
            rows = parse_rows(output)
            if name == "matrix":
                for p in "01xz":
                    for c in "01xz":
                        label = "matrix-" + p + c
                        row = rows[label]
                        if conjunction(p, inverse(c)) == "0":
                            success(row, 1, c)
                        else:
                            failure(row, expected[0], "root")
                            failure(rows[label + "-retry"], expected[0], "root")
                            success(rows[label + "-reset"], 1, "1")
            elif name == "snapshots":
                for label, epoch, value in (
                    ("state-low", 1, 3),
                    ("state-rise", 2, 3),
                    ("state-held", 3, 9),
                    ("state-fall", 4, 9),
                    ("state-host-reset", 1, 3),
                ):
                    success(rows[label], epoch, format(value, "08b"))
                messages = {item["message"]: item for item in expected}
                failure(rows["state-fail-between"], messages["between"], "root", 4)
                failure(
                    rows["state-physical-reset-retry"], messages["between"], "root", 4
                )
                failure(rows["state-fail-after-held"], messages["after"], "root", 1)
                failure(rows["state-fail-allow-falling"], messages["allow"], "root")
                primitive = rows["state-primitive-precedence"]
                assert (
                    primitive["phase"] == 2
                    and primitive["code"] == "runtime_failure"
                    and primitive["id"] is None
                ), primitive
                assert "DIRECT state-discard-clock-rollback" in output
            elif name == "hierarchy":
                success(rows["hierarchy-0"], 1, "00")
                success(rows["hierarchy-1"], 1, "00")
                failure(
                    rows["hierarchy-2"],
                    expected_groups[0][0],
                    "root." + hierarchy_names[1],
                )
                failure(
                    rows["hierarchy-3"],
                    expected_groups[0][0],
                    "root." + hierarchy_names[0],
                )
            elif name == "collections":
                failure(rows["collection-0"], family, "root.cells[1][2]")
                failure(rows["collection-1"], ordinary, "root.tail")
                success(rows["collection-2"], 1, "1")
                for c in "01xz":
                    for r in "01xz":
                        row = rows["collection-matrix-" + c + r]
                        if conjunction(inverse(r), inverse(c)) == "0":
                            success(row, 1, "1")
                        else:
                            failure(row, family, "root.cells[1][2]")
            elif name == "address_grants":

                def address_bits(*values):
                    return "".join(format(value, "08b") for value in values)

                for label, epoch, value in (
                    ("address-low", 1, address_bits(0, 0, 0, 0, 0, 0, 17, 34)),
                    ("address-rise", 2, address_bits(0, 0, 0, 0, 0, 0, 17, 34)),
                    (
                        "address-observe",
                        3,
                        address_bits(17, 238, 34, 221, 17, 34, 51, 68),
                    ),
                    ("address-host-reset", 1, address_bits(0, 0, 0, 0, 0, 0, 51, 68)),
                    (
                        "address-observe-reset",
                        2,
                        address_bits(51, 204, 68, 187, 51, 68, 51, 68),
                    ),
                ):
                    success(rows[label], epoch, value)
                failure(rows["address-failure"], expected[0], "root", 3)
                failure(rows["address-terminal"], expected[0], "root", 3)
                assert (
                    "DIRECT address-domains-owner-check-suffix-discard-clock-rollback"
                    in output
                )
            elif name == "domains":
                for label, epoch, value in (
                    ("domains-low", 1, "00"),
                    ("domains-only-b", 2, "00"),
                    ("domains-observe-b", 3, "01"),
                    ("domains-rise-a", 4, "01"),
                    ("domains-observe-both", 5, "11"),
                    ("domains-host-reset", 1, "00"),
                ):
                    success(rows[label], epoch, value)
                failure(
                    rows["domains-reset-candidate-failure"], expected[0], "root.aaa", 5
                )
                failure(rows["domains-terminal-reset"], expected[0], "root.aaa", 5)
                assert (
                    "DIRECT distinct-domains-reset-candidate-and-clock-rollback"
                    in output
                )
            else:
                assert "DIRECT all-seven-leaves-barrier-reset-and-delayed-age" in output
        if name == "matrix":
            config = root / "shared-runner-config.json"
            config.write_text(
                json.dumps(
                    {
                        "schema": "pycircuit-model-config",
                        "version": "1",
                        "max_ticks": 8,
                        "max_domain_cycles": {},
                        "deadlock_window": None,
                    },
                    sort_keys=True,
                    separators=(",", ":"),
                )
                + "\n"
            )
            integration_traces = []
            for workers in (1, 2):
                events = root / (f"shared-runner-workers-{workers}.jsonl")
                output = run([runner, workers, config, events]).stdout
                integration_traces.append(output)
                rows = parse_rows(output)
                failure(rows["runner-failure"], expected[0], "root", 1)
                failure(rows["runner-retry"], expected[0], "root", 1)
                assert "RUNNER initialized=1 drives=2 samples=1 bounded=8" in output
                records = [json.loads(line) for line in events.read_text().splitlines()]
                assert len(records) == 1, records
                result = records[0]
                assert (
                    result["kind"] == "result"
                    and result["status"] == "FAILED"
                    and result["epoch_time"] == "1"
                ), result
                error = result["error"]
                assert (
                    error["code"] == "source_check_failed" and error["phase"] == "check"
                ), error
                assert (
                    error["message"] == expected[0]["message"]
                    and error["instance"] == "root"
                ), error
                assert (
                    error["source"] == expected[0]["location"]
                    and error["check_id"] == expected[0]["id"]
                ), error
            assert (
                integration_traces[0] == integration_traces[1]
            ), "shared runner worker-dependent diagnostics"
        assert traces[0] == traces[1], (
            name,
            "worker-dependent diagnostics or behavior",
        )
        if name in {"snapshots", "domains"}:
            # Preserve the normal seven DUTs and run this narrow access-only copy
            # separately. The existing family capture methods are unchanged.
            before = {path: digest(generated / path) for path in manifest["files"]}
            variant = root / ("completion-access-" + name)
            shutil.copytree(generated, variant)
            header_path = "sources/execution/" + name + ".hpp"
            header = variant / header_path
            pristine = header.read_bytes()
            count = len(manifest["checks"])
            private_block = (
                "private:\n  std::array<std::string, "
                + str(count)
                + "> pyc_check_instances_;\n  std::shared_ptr<pyc_family_Top<1>> pyc_implementation;"
            )
            text = pristine.decode()
            assert (
                text.count(private_block) == 1
            ), "root scalar access block must be unique"
            public_block = private_block.replace("private:", "public:", 1)
            access = text.replace(private_block, public_block, 1).encode()
            assert (
                access != pristine
                and access.replace(public_block.encode(), private_block.encode(), 1)
                == pristine
            )
            header.write_bytes(access)
            assert all(
                digest(variant / path) == old
                for path, old in before.items()
                if path != header_path
            )
            completion_runner = root / ("completion-runner-" + name)
            variant_cpp = [
                variant / path for path in manifest["files"] if path.endswith(".cpp")
            ]
            run(
                [
                    args.cxx,
                    "-std=c++20",
                    "-O0",
                    "-g",
                    "-pthread",
                    "-DT3_COMPLETION=" + str(case_index),
                    "-I" + str(repo / "include"),
                    "-I" + str(variant),
                    Path(__file__).with_name("source-check-completion.cpp"),
                    *variant_cpp,
                    runtime,
                    "-o",
                    completion_runner,
                ]
            )
            variant_traces = []
            for workers in (1, 2):
                output = run([completion_runner, workers]).stdout
                variant_traces.append(output)
                actual = {}
                for line in output.splitlines():
                    fields = line.split()
                    assert len(fields) == 9 and fields[0] == "COMPLETION", line
                    label = fields[1]
                    assert label not in actual
                    actual[label] = {
                        "accepted": bool(int(fields[2])),
                        "phase": int(fields[3]),
                        "code": decode(fields[4]),
                        "message": decode(fields[5]),
                        "instance": decode(fields[6]),
                        "source": (
                            json.loads(decode(fields[7])) if fields[7] != "-" else None
                        ),
                        "id": (
                            json.loads(decode(fields[8])) if fields[8] != "-" else None
                        ),
                    }
                runtime_labels = (
                    [
                        "snapshots-later-check-missing",
                        "snapshots-earlier-false-later-missing",
                        "snapshots-reset-only-missing",
                    ]
                    if name == "snapshots"
                    else [
                        "domains-earlier-false-later-reset-missing",
                        "domains-grandchild-authoritative-reset-missing",
                    ]
                )
                for label in runtime_labels:
                    row = actual[label]
                    assert row == {
                        "accepted": False,
                        "phase": 3,
                        "code": "runtime_failure",
                        "message": "model check failed",
                        "instance": "",
                        "source": None,
                        "id": None,
                    }, row
                source_labels = (
                    {"snapshots-restored-check": (expected[0], "root")}
                    if name == "snapshots"
                    else {
                        "domains-restored-later-reset": (expected[0], "root.zzz"),
                        "domains-restored-grandchild-reset": (
                            expected[1],
                            "root.aaa.pure",
                        ),
                    }
                )
                for label, (metadata, instance) in source_labels.items():
                    row = actual[label]
                    assert row == {
                        "accepted": False,
                        "phase": 3,
                        "code": "source_check_failed",
                        "message": metadata["message"],
                        "instance": instance,
                        "source": metadata["location"],
                        "id": metadata["id"],
                    }, row
                if name == "snapshots":
                    assert actual["snapshots-restored-reset"] == {
                        "accepted": True,
                        "phase": 0,
                        "code": "",
                        "message": "",
                        "instance": "",
                        "source": None,
                        "id": None,
                    }
                assert len(actual) == (5 if name == "snapshots" else 4)
            assert (
                variant_traces[0] == variant_traces[1]
            ), "completion classification differs by workers"
            assert {
                path: digest(generated / path) for path in manifest["files"]
            } == before, "pristine generated DUT drift"
            completion_variants.append(
                {
                    "case": name,
                    "access_only": True,
                    "changed_path": header_path,
                    "old_access": "private:",
                    "new_access": "public:",
                    "pristine_sha256": hashlib.sha256(pristine).hexdigest(),
                    "variant_sha256": hashlib.sha256(access).hexdigest(),
                    "all_other_generated_files_unchanged": True,
                    "workers": [1, 2],
                    "runner_sha256": digest(completion_runner),
                    "output": variant_traces[0],
                }
            )
        products.append(
            {
                "case": name,
                "input_sha256": digest(final),
                "runner_sha256": digest(runner),
                "route": (
                    "public source compile/link + prepared native emitter"
                    if name in {"matrix", "snapshots", "hierarchy", "address_grants"}
                    else "declared common final IR + same prepared native emitter"
                ),
                "workers": [1, 2],
                "native_emission": emission,
                "generated": {
                    path: digest(generated / path) for path in manifest["files"]
                },
            }
        )
    report = {
        "scope": "native development only; public checked emission and RTL acceptance remain open",
        "artifact_directory": str(root),
        "products": products,
        "completion_access_variants": completion_variants,
        "shared_SystemRunner": {
            "workers": [1, 2],
            "max_ticks": 8,
            "drives": 2,
            "successful_samples": 1,
            "failure_epoch": 1,
            "terminal_retry": True,
            "exact_error_result_record": True,
        },
        "fixtures": {
            path.name: digest(path) for path in fixtures.iterdir() if path.is_file()
        },
        "remaining": [
            "genuine RTL/synthesis safety and wrapper lifecycle",
            "live external frame mutation",
            "RTL deep zero-delay settlement",
            "native FIFO full replacement and masked multi-byte tails beyond this barrier slice",
        ],
    }
    (evidence / "results.json").write_text(json.dumps(report, indent=2) + "\n")
    print(
        "PASS: actual native checked DUTs, workers1/2, complete metadata, reset/discard and seven-leaf barrier; RTL remains open"
    )  # noqa: T201 - standalone gate receipt


if __name__ == "__main__":
    main()
