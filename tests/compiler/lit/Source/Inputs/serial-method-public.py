"""Public serial Method unit closure, real lowering stages and execution oracle."""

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

from structured_fields import runtime_archive


def swap_declarations(text, first, second):
    """Permute real callback declarations, retaining the independent oracle."""
    tree = ast.parse(text)
    for module in tree.body:
        if not isinstance(module, ast.FunctionDef):
            continue
        declarations = {item.name: item for item in module.body
                        if isinstance(item, ast.FunctionDef)}
        if first not in declarations or second not in declarations:
            continue
        a, b = declarations[first], declarations[second]
        start_a = min([a.lineno, *(d.lineno for d in a.decorator_list)]) - 1
        start_b = min([b.lineno, *(d.lineno for d in b.decorator_list)]) - 1
        assert a.end_lineno <= start_b
        lines = text.splitlines(keepends=True)
        return "".join(lines[:start_a] + lines[start_b:b.end_lineno]
                       + lines[a.end_lineno:start_b] + lines[start_a:a.end_lineno]
                       + lines[b.end_lineno:])
    raise AssertionError(("missing callback permutation", first, second))


parser = argparse.ArgumentParser()
for name in ("repo", "source-compiler", "linker", "emitter", "optimizer", "cxx",
             "iverilog", "vvp", "scratch"):
    parser.add_argument("--" + name, required=True)
parser.add_argument("--dynamic-only", action="store_true")
args = parser.parse_args()
repo = Path(args.repo).resolve()
fixtures = Path(__file__).resolve().parent
retained = Path(args.scratch).resolve()
retained.mkdir(parents=True, exist_ok=True)
# Keep every invocation's complete artifacts, including failures. Fresh output
# paths make reruns independent without weakening in-run no-clobber checks.
scratch = Path(tempfile.mkdtemp(prefix="run-", dir=retained)).resolve()
(retained / "latest-run.txt").write_text(str(scratch) + "\n")
env = dict(os.environ, PYTHONPATH=str(repo / "python"), PYTHONDONTWRITEBYTECODE="1",
           PYCIRCUIT_SOURCE_COMPILER=args.source_compiler,
           PYCIRCUIT_LINKER=args.linker, PYCIRCUIT_EMITTER=args.emitter)
commands = []


def run(command, accepted=True, expected_exit=None):
    command = list(map(str, command))
    result = subprocess.run(command, cwd=repo, env=env, capture_output=True,
                            text=True, timeout=240)
    expected_status = expected_exit if expected_exit is not None else (0 if accepted else 1)
    commands.append({"command": command, "exit_status": result.returncode,
                     "expected_exit": expected_status,
                     "stdout": result.stdout, "stderr": result.stderr})
    (scratch / "commands.json").write_text(json.dumps(commands, indent=2) + "\n")
    assert result.returncode == expected_status, commands[-1]
    assert "Assertion failed" not in result.stderr and "Traceback" not in result.stderr, commands[-1]
    if expected_status != 0:
        assert result.stderr.strip(), commands[-1]
    return result


def cli(*arguments, accepted=True):
    return run([sys.executable, "-m", "pycircuit.cli", *arguments], accepted)


def digest(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def snapshot(path):
    return {p.relative_to(path).as_posix(): p.read_bytes()
            for p in path.rglob("*") if p.is_file()}


def payload(unit, kind):
    return unit / json.loads((unit / "unit.json").read_text())["files"][kind]


def emitted_source_text(bundle, source_owner, role):
    manifest = json.loads((bundle / "generated.json").read_text())
    group = next(group for group in manifest["source_groups"]
                 if group["source"] == source_owner)
    paths = [row["path"] for row in manifest["files"]
             if row["path"] in group["files"] and row["role"] == role]
    assert paths, (source_owner, role)
    return "\n".join((bundle / path).read_text() for path in paths)


def emitted_instance_name(actual, source_name):
    # FinalCppNames owns a common injective native/RTL spelling: simple names
    # remain literal; escaped identifiers are pyc_ plus UTF-8 hex. Select from
    # actual declarations rather than duplicating its reserved-keyword list.
    candidates = {"pyc_instance_" + source_name,
                  "pyc_instance_pyc_" + source_name.encode().hex()}
    found = actual & candidates
    assert len(found) == 1, (source_name, actual, found)
    return found.pop()


def compile_unit(source, path, output, imports=()):
    arguments = ["compile", "-c", path, "--source-root", source,
                 "--package-prefix", "serial_methods", "-o", output]
    for unit in imports:
        arguments.extend(("-I", unit))
    cli(*arguments)


def replay_arguments(units, top):
    # Match public _driver.py's SourceOwner ordering using the exact published
    # body/header bytes. No test-side merging or location/summary rewriting.
    ordered = sorted(units, key=lambda unit: tuple(
        json.loads((unit / "unit.json").read_text())["source"][key]
        for key in ("package", "path")))
    command = [args.linker]
    for unit in ordered:
        command.extend(("--body", payload(unit, "body"),
                        "--header", payload(unit, "interface")))
    return [*command, "--top", top, "--target", "final"]


def prepare_native_probe(case):
    cpp_originals = snapshot(case / "cpp")
    probe = case / "native-probe"
    shutil.copytree(case / "cpp", probe)
    visibility = {}
    for header in probe.rglob("*.hpp"):
        original = header.read_text()
        changed = "".join(line.replace("private:", "public:")
                          if line.strip() == "private:" else line
                          for line in original.splitlines(keepends=True))
        before_lines, after_lines = original.splitlines(), changed.splitlines()
        assert len(before_lines) == len(after_lines), header
        changed_lines = []
        for number, (left_line, right_line) in enumerate(zip(before_lines, after_lines, strict=True), 1):
            assert left_line == right_line or (left_line.strip() == "private:"
                                               and right_line.strip() == "public:"), (header, number)
            if left_line != right_line:
                changed_lines.append(number)
        if changed_lines:
            header.write_text(changed)
            visibility[header.relative_to(probe).as_posix()] = {
                "original_sha256": hashlib.sha256(original.encode()).hexdigest(),
                "probe_sha256": digest(header), "access_specifier_lines": changed_lines}
    return cpp_originals, probe, visibility


def link_saved(units, top, case):
    graph = case / "design.gfir"
    final, replay = case / "public-final.ac", case / "native-replay.ac"
    cli("link", "--target", "gfir", *units, "--top", top, "-o", graph)
    cli("link", "--from-gfir", graph, "--target", "final", "-o", final)
    replay_bundle = case / "native-replay.gfir"
    run([*replay_arguments(units, top), "--output", replay_bundle])
    receipt = json.loads((graph / "gfir.json").read_text())
    compact = graph / receipt["design"]["path"]
    replay_receipt = json.loads((replay_bundle / "gfir.json").read_text())
    replay_compact = replay_bundle / replay_receipt["design"]["path"]
    assert compact.read_bytes() == replay_compact.read_bytes()
    run([args.optimizer, replay_compact, "--gfir-to-hwir", "--ac-verify-hardware", "-o", replay])
    assert final.read_bytes() == replay.read_bytes()
    return graph, compact, final, replay


def protection_checks(graph, final, directory, units, top):
    directory.mkdir()
    sentinel = directory / "sentinel"
    sentinel.write_bytes(b"existing artifact bytes\n")
    protected = {path: snapshot(path) for path in (*units, graph)}
    final_bytes = final.read_bytes()
    public_source = ("link", *units, "--top", top, "--target", "gfir")
    refine = ("link", "--from-gfir", graph, "--target", "final")
    dangling = directory / "absent" / "final.ac"
    source = payload(units[0], "body")
    aliases = (directory / "body-symlink.ac", directory / "body-hardlink.ac")
    aliases[0].symlink_to(source)
    os.link(source, aliases[1])
    # Each rejection is pinned to its exact driver/native diagnostic.
    unmanaged = "pycircuit link: unmanaged publication input is not accepted: "
    checks = [
        ("source-output-alias", (*public_source, "-o", units[0], "--replace"),
         "pycircuit link: publication lock paths are equal or ancestor-related: "
         + str(units[0]) + " and " + str(units[0])),
        ("saved-graph-output-alias", (*refine, "-o", graph, "--replace"),
         "pycircuit link: GFIR input and publication output overlap"),
        ("unmanaged-existing-output", (*refine, "-o", sentinel, "--replace"),
         unmanaged + str(sentinel)),
        ("missing-parent", (*refine, "-o", dangling),
         "pycircuit link: publication parent does not exist"),
        ("existing-final", (*refine, "-o", final),
         "pycircuit link: publication destination already exists"),
        ("symlink-input-alias", (*refine, "-o", aliases[0], "--replace"),
         unmanaged + str(aliases[0])),
        ("hardlink-input-alias", (*refine, "-o", aliases[1], "--replace"),
         unmanaged + str(aliases[1])),
    ]
    for name, command, message in checks:
        rejected = cli(*command, accepted=False)
        assert rejected.stderr.strip() == message, (name, rejected.stderr)
        assert {path: snapshot(path) for path in protected} == protected, name
        assert final.read_bytes() == final_bytes
        assert sentinel.read_bytes() == b"existing artifact bytes\n"
        assert not dangling.exists()
        assert all(alias.read_bytes() == source.read_bytes() for alias in aliases)
    rejected = directory / "invalid-final.ac"
    failed = run([*replay_arguments(units, top), "--output", rejected, "--output", rejected],
                 accepted=False, expected_exit=2)
    assert failed.stderr.strip() == "error: duplicate --output", failed.stderr
    failed = run([args.linker, "--design", final, "--verify-only", "--output", rejected],
                 accepted=False, expected_exit=2)
    assert failed.stderr.strip() == (
        "error: --verify-only requires either --design with an optional entry-owner "
        "report, or exactly one --body/--header pair with an optional unit-owner report"
    ), failed.stderr
    # The retired transaction stage pair is a usage error on the verify and the
    # former emit entrances alike, before any output is created.
    stage_pair = ("--transaction-input-out", rejected, "--transaction-output-out", rejected)
    failed = run([args.linker, "--design", final, "--verify-only", *stage_pair],
                 accepted=False, expected_exit=2)
    assert failed.stderr.strip() == "error: unknown option '--transaction-input-out'", failed.stderr
    failed = run([args.linker, "--design", final, "--target", "cpp",
                  "--output", directory / "bad-emitted.cpp", *stage_pair],
                 accepted=False, expected_exit=2)
    assert failed.stderr.strip() == "error: unknown option '--transaction-input-out'", failed.stderr
    assert not rejected.exists() and not (directory / "bad-emitted.cpp").exists()
    return [name for name, _, _ in checks] + [
        "native-duplicate-output", "native-verify-output",
        "legacy-stage-option", "legacy-emit-stage-option"]

runtime = runtime_archive(args.source_compiler)
owners = ("count", "before", "middle", "saved", "after", "old_seen", "payload",
          "copied", "held", "identity")
summaries = []
cases = [(mode, *values) for mode in ("local", "cross", "root")
         for values in ((7, 5, 1, 2, 3, 4), (13, 4091, 17, 29, 7, 31))]
if args.dynamic_only:
    cases = []
for mode, width, initial, first, second, bias, last in cases:
    case = scratch / f"{mode}-width-{width}"
    case.mkdir()
    source = case / "source"
    source.mkdir()
    provider_name = "local_owner.py" if mode == "local" else "cross_provider.py"
    owner_text = (fixtures / "serial-method" / provider_name).read_text()
    provider_path = source / provider_name
    text = owner_text.replace("u7", f"u{width}").replace("= 5\n", f"= {initial}\n")
    text = text.replace("bias = 3\n", f"bias = {bias}\n")
    text = text.replace("add(1)", f"add({first})").replace("chain(2)", f"chain({second})")
    text = text.replace("add(4)", f"add({last})")
    if width == 13 and mode == "local":
        text = swap_declarations(text, "step", "inspect")
    provider_path.write_text(text)
    (case / provider_name).write_text(text)
    provider = case / "provider"
    compile_unit(source, provider_path, provider)
    # Parent compilation sees only the published header and receipt. Restore
    # exact body/depfile bytes for the explicit link closure afterward.
    hidden = case / "unavailable-provider"
    hidden.mkdir()
    moved = (provider_path, payload(provider, "body"), payload(provider, "depfile"))
    for path in moved:
        path.rename(hidden / path.name)
    imports = [provider]
    if mode != "local":
        relay_path = source / "cross_relay.py"
        relay_text = (fixtures / "serial-method/cross_relay.py").read_text()
        relay_text = relay_text.replace("add(1)", f"add({first})")
        relay_text = relay_text.replace("chain(2)", f"chain({second})")
        relay_text = relay_text.replace("add(4)", f"add({last})")
        relay_path.write_text(relay_text)
        (case / relay_path.name).write_text(relay_text)
        relay = case / "relay"
        compile_unit(source, relay_path, relay, imports)
        relay_hidden = hidden / "relay"
        relay_hidden.mkdir()
        relay_moved = (relay_path, payload(relay, "body"), payload(relay, "depfile"))
        for path in relay_moved:
            path.rename(relay_hidden / path.name)
        imports.append(relay)
        parent_path = source / "cross_consumer.py"
        parent_text = (fixtures / "serial-method/cross_consumer.py").read_text()
        if width == 13:
            parent_text = swap_declarations(parent_text, "advance_left", "advance_right")
        parent_path.write_text(parent_text)
    else:
        parent_path = source / "composition.py"
        parent_path.write_text("from pycircuit import module\n"
                              "from serial_methods.local_owner import LocalOwner\n"
                              "@module\ndef Top() -> None:\n"
                              "    left = LocalOwner()\n    right = LocalOwner()\n")
    (case / parent_path.name).write_text(parent_path.read_text())
    parent = case / "parent"
    compile_unit(source, parent_path, parent, imports)
    depfile = payload(parent, "depfile").read_text()
    assert str(payload(provider, "interface")) in depfile
    assert str(provider_path) not in depfile and str(payload(provider, "body")) not in depfile
    assert not provider_path.exists()
    if mode != "local":
        assert str(payload(relay, "interface")) in depfile
        assert str(relay_path) not in depfile and str(payload(relay, "body")) not in depfile
        assert not relay_path.exists()
        for path in relay_moved[1:]:
            (relay_hidden / path.name).rename(path)
    for path in moved[1:]:
        (hidden / path.name).rename(path)
    units = (parent, *imports)
    top = ("serial_methods.composition.Top" if mode == "local" else
           "serial_methods.cross_provider.Counter" if mode == "root" else
           "serial_methods.cross_consumer.Top")
    graph, before, final, replay = link_saved(units, top, case)
    graph_text, final_text = before.read_text(), final.read_text()
    assert any("ac.source.call " in payload(unit, "body").read_text() for unit in units)
    assert "gfir.rule " in graph_text
    assert "gfir.var " in graph_text and '"ac.rule"' in final_text
    definitions = re.findall(r"^  gfir\.module ", graph_text, re.M)
    final_definitions = re.findall(r'^  "ac\.module"\(\)', final_text, re.M)
    assert len(definitions) == len(final_definitions)
    assert final_text.count("ac.instance(") == (
        graph_text.count("gfir.instance ") + graph_text.count("gfir.var ")
    )
    assert not re.search(r'\bgfir\.(?:var|method|rule|call|if)\b', final_text)
    protected_cases = protection_checks(graph, final, case / "protection", units, top)

    provider_owner = json.loads((provider / "unit.json").read_text())["source"]
    parent_owner = json.loads((parent / "unit.json").read_text())["source"]
    root_owner = provider_owner if mode == "root" else parent_owner
    source_paths = {json.loads((unit / "unit.json").read_text())["source"]["path"] for unit in units}
    for target in ("cpp", "verilog"):
        cli("emit", final, "--target", target, "-o", case / target)
        groups = json.loads((case / target / "generated.json").read_text())["source_groups"]
        emitted_paths = {group["source"]["path"] for group in groups}
        assert root_owner["path"] in emitted_paths <= source_paths
        if mode == "local":
            assert emitted_paths == source_paths

    storage_owner = parent_owner if mode == "cross" else provider_owner
    owner_header = emitted_source_text(case / "cpp", storage_owner, "header")
    owner_rtl = emitted_source_text(case / "verilog", storage_owner, "rtl")
    native_states = set(re.findall(
        r"(?m)^\s*std::shared_ptr<gfsim::collection_storage<[^;\n]+>>\s+(pyc_instance_\w+)_state;",
        owner_header))
    rtl_states = set(re.findall(r"\b(?:dff|dffe)\b[^\n]*\s+(pyc_instance_\w+)\s*\(", owner_rtl))
    assert native_states == rtl_states
    if mode == "local":
        parent_header = emitted_source_text(case / "cpp", parent_owner, "header")
        parent_rtl = emitted_source_text(case / "verilog", parent_owner, "rtl")
        native_instances = set(re.findall(
            r"(?m)^\s*std::shared_ptr<[^;\n]*::pyc_family_\w+<pyc_count>>\s+(pyc_instance_\w+);",
            parent_header))
        rtl_instances = set(re.findall(r"\b(pyc_instance_\w+)\s*\(", parent_rtl))
        assert native_instances == rtl_instances and len(native_instances) == 2
        instance_names = {side: emitted_instance_name(native_instances, side)
                          for side in ("left", "right")}
        owner_names = {name: emitted_instance_name(native_states, name) for name in owners}
        assert set(owner_names.values()) == native_states
        state_paths = [(f"family->{stem}", f"dut.dut.{stem}", owner_names)
                       for stem in instance_names.values()]
    elif mode == "cross":
        # Cross-instance HWIR includes a distinct physical state per resolved
        # logical path, even when the runtime top is flattened.
        instance_names = {"left": "left.counter", "right": "right.counter", "idle": "idle"}
        owner_names = {
            side: {name: emitted_instance_name(native_states, f"__acir_instance.{logical}.{name}")
                   for name in owners}
            for side, logical in instance_names.items()
        }
        assert {name for states in owner_names.values() for name in states.values()} == native_states
        state_paths = [("family", "dut.dut", states) for states in owner_names.values()]
    else:
        instance_names = {}
        owner_names = {name: emitted_instance_name(native_states, name) for name in owners}
        assert set(owner_names.values()) == native_states
        state_paths = [("family", "dut.dut", owner_names)]

    # Reuse the existing queue-source storage probe pattern. Every native
    # translation unit and the driver use the same copied headers, with only
    # standalone access specifiers changed; no mixed class definitions or
    # modified transition/Work calculations enter this execution.
    cpp_originals, probe, visibility = prepare_native_probe(case)
    # The compiler owns plain-DFF versus DFFE selection for these states. A
    # plain DFF has no enable pin, so its probe observes a constant-one commit
    # condition; DFFE keeps its real enable.
    state_kinds = {
        match.group(2): match.group(1)
        for match in re.finditer(
            r"collection_storage<::gfsim::(dff|dffe)_kernel<.*?>>\s+"
            r"(pyc_instance_\w+)_state;",
            owner_header,
        )
    }
    cpp_probes, rtl_probes = [], []
    for native_owner, rtl_owner, states in state_paths:
        for owner in owners:
            stem = states[owner]
            if state_kinds.get(stem) == "dff":
                cpp_probes.append(
                    f"probe(*{native_owner}->{stem}_state, {native_owner}->{stem}_d, true);"
                )
                rtl_probes.append(
                    f'$write(" %b %b %b %b", {rtl_owner}.{stem}.q, '
                    f"{rtl_owner}.{stem}.d, 1'b1, "
                    f"{rtl_owner}.{stem}.managed.clock_current);"
                )
            else:
                cpp_probes.append(f"probe(*{native_owner}->{stem}_state, {native_owner}->{stem}_d, "
                                  f"{native_owner}->{stem}_en);")
                rtl_probes.append(f'$write(" %b %b %b %b", {rtl_owner}.{stem}.q, '
                                  f'{rtl_owner}.{stem}.d, {rtl_owner}.{stem}.en, '
                                  f'{rtl_owner}.{stem}.managed.clock_current);')
    left, left_rtl, left_states = state_paths[0]
    injection_cpp = "\n".join(
        f'if ({token} != "-") inject(*{left}->{left_states[owner]}_state, '
        f'{left}->{left_states[owner]}_q, {token});'
        for token, owner in (("count", "count"), ("payload", "payload")))
    injection_rtl = "\n".join(
        f'if ({token}_text != "-") begin\n'
        f'  if ($sscanf({token}_text, "%b", {token}_bits) != 1) $fatal(1, "invalid injection");\n'
        f'  {left_rtl}.{left_states[owner]}.q_current = {token}_bits;\nend'
        for token, owner in (("count", "count"), ("payload", "payload")))
    driver = case / "driver.cpp"
    default_checks = []
    if mode == "root":
        all_rtl_inputs = re.findall(r"(?m)^  input .* (\w+),?$", owner_rtl)
        # These are emitter-owned verification controls, not ACIR Module
        # inputs. Their exact spellings are reserved generated names; an
        # authored pyc_* port is injectively hex-escaped by FinalCppNames.
        managed_inputs = {"pyc_phase", "pyc_root_commit_ok", "pyc_reset_active"}
        assert managed_inputs <= set(all_rtl_inputs)
        physical_inputs = [name for name in all_rtl_inputs
                           if name not in managed_inputs]
        assert physical_inputs[:2] == ["pyc_7079635f636c6b", "pyc_7079635f727374"]
        for port in physical_inputs[2:]:
            default_checks.append(f"static_assert(!requires(Root value) {{ value.{port}; }});")
            default_checks.append(f"require_zero(root.pyc_implementation->{port}.element(0));")
    driver.write_text((fixtures / "serial-method-public.cpp").read_text()
                      .replace("@WIDTH@", str(width)).replace("@INJECT@", injection_cpp)
                      .replace("@DEFAULT_CHECKS@", "\n".join(default_checks))
                      .replace("@PROBES@", "\n".join(cpp_probes)))
    bench = case / "tb.sv"
    bench.write_text((fixtures / "serial-method-public.sv").read_text()
                     .replace("@WIDTH_MINUS_ONE@", str(width - 1)).replace("@INJECT@", injection_rtl)
                     .replace("@PROBES@", "\n".join(rtl_probes)))
    def bits(value, active_width=width):
        return format(value % (1 << active_width), f"0{active_width}b")

    mixed = "z" + "0" * (width - 3) + "x1"
    rows = [(0, 0, 0, bits(initial + 19), mixed), (1, 0, 0, "-", "-"),
            (1, 0, 0, "-", "-"), (0, 0, 0, "-", "-"),
            (1, 0, 1, "-", "-"), (1, 0, 1, "-", "-"),
            (1, 0, 0, "-", "-"), (0, 0, 0, "-", "-"),
            (1, 1, 1, "-", "-"), (1, 0, 0, "-", "-"),
            (0, 0, 0, "-", "-"), (1, 1, 0, "-", "-"),
            (1, 0, 0, "-", "-"), (0, 0, 0, bits((1 << width) - 2), "x" * width),
            (1, 0, 0, "-", "-"), (0, 0, 0, "-", "z" * width),
            (1, 0, 0, "-", "-"), (0, 0, 0, "-", "-"),
            (1, 1, 0, "-", "-"), (0, 0, 0, "-", "-"),
            (1, 0, 0, "-", "-"), (0, 0, 0, "-", "-")]
    stimuli = case / "stimuli.txt"
    stimuli.write_text("".join(" ".join(map(str, row)) + "\n" for row in rows))
    receipt = json.loads((probe / "generated.json").read_text())
    cpp = [probe / row["path"] for row in receipt["files"] if row["path"].endswith(".cpp")]
    executable = case / "native-runner"
    run([args.cxx, "-std=c++20", "-pthread", "-I" + str(repo / "include"),
         "-I" + str(probe), driver, *cpp, runtime, "-o", executable])
    traces = []
    for workers in (1, 2):
        trace = case / f"native-workers-{workers}.txt"
        trace.write_text(run([executable, workers, stimuli]).stdout)
        traces.append(trace)
    assert traces[0].read_bytes() == traces[1].read_bytes()
    if mode == "root":
        for workers in (1, 2):
            trace = case / f"native-direct-root-workers-{workers}.txt"
            trace.write_text(run([executable, workers, stimuli, "direct"]).stdout)
            traces.append(trace)
    rtl_receipt = json.loads((case / "verilog/generated.json").read_text())
    rtl = [case / "verilog" / row["path"] for row in rtl_receipt["files"] if row["role"] == "rtl"]
    rtl.sort(key=lambda path: (path.name != "design_top.sv", str(path)))
    rtl_executable = case / "rtl-runner"
    run([args.iverilog, "-g2012", "-s", "tb", "-o", rtl_executable,
         repo / "include/verilog/dff.v",
         repo / "include/verilog/dffe.v", *rtl, bench])
    trace = case / "rtl-four-state.txt"
    trace.write_text(run([args.vvp, rtl_executable, "+stimuli=" + str(stimuli)]).stdout)
    traces.append(trace)
    oracle = [sys.executable, repo / "tests/compiler/oracles/serial_method_oracle.py",
              "--stimuli", stimuli, "--mode", mode]
    for name, value in (("width", width), ("initial", initial), ("first", first),
                        ("second", second), ("bias", bias), ("last", last)):
        oracle.extend(("--" + name, value))
    for trace in traces:
        oracle.extend(("--trace", trace))
    run(oracle)
    assert snapshot(case / "cpp") == cpp_originals
    summaries.append({"mode": mode, "width": width, "frames": len(rows), "provider_python_unavailable": True,
                      "provider_body_unavailable_during_consumer_compile": True,
                      "structured_gfir_sha256": digest(before), "verified_final_sha256": digest(final),
                      "public_final_sha256": digest(final), "replay_final_sha256": digest(replay),
                      "native_probe": "access-only instrumented generated headers; no behavior patch",
                      "visibility": visibility, "generated_cpp_originals_preserved": True,
                      "probe_owners": owner_names, "probe_instances": instance_names,
                      "protected_failures": protected_cases})

def definition_text(text, name, target):
    if target == "cpp":
        names = set(re.findall(r"(?m)^class (pyc_family_\w+) final \{", text))
        candidates = {"pyc_family_" + name, "pyc_family_pyc_" + name.encode().hex()}
        selected = names & candidates
        assert len(selected) == 1, (name, names)
        start = text.index("class " + selected.pop() + " final {")
        end = text.index("\n};", start) + len("\n};")
    else:
        names = re.findall(r"(?m)^module (\w+) \(", text)
        selected = [item for item in names if item.endswith("_" + name)]
        assert len(selected) == 1, (name, names)
        start = text.index("module " + selected[0] + " (")
        end = text.index("endmodule", start) + len("endmodule")
    return text[start:end]


oracle_path = repo / "tests/compiler/oracles/serial_method_oracle.py"
oracle_spec = importlib.util.spec_from_file_location("serial_method_oracle", oracle_path)
oracle_module = importlib.util.module_from_spec(oracle_spec)
oracle_spec.loader.exec_module(oracle_module)
# Nominal values are ordinary local payloads. The consumer compiles with only
# the published provider interface, then both emitters consume one final IR.
case = scratch / "nominal-local-joins"
case.mkdir()
source = case / "source"
source.mkdir()
provider_path = source / "nominal_provider.py"
provider_path.write_text("""import pycircuit as ac
from enum import Enum
@ac.encoding(width=8)
class Tag(Enum):
    ZERO = 0
    FIVE = 5
@ac.struct
class Cell:
    data: ac.u8
    tag: Tag
@ac.struct
class Pair:
    left: Cell
    right: Cell
@ac.struct
class Result:
    packet: Pair
    saved: Pair
    direct: Tag
@ac.module
def NominalOwner():
    @ac.method
    def assemble(flag: ac.u1, incoming: Pair, replacement: Cell) -> Result:
        local = incoming
        saved = local
        local.left.data = incoming.right.data
        if flag:
            local.left = replacement
        else:
            local.right.tag = replacement.tag
        direct = incoming.left.tag
        if flag:
            direct = replacement.tag
        return Result(packet=local, saved=saved, direct=direct)
""")
provider = case / "provider"
compile_unit(source, provider_path, provider)
hidden = case / "hidden-provider"
hidden.mkdir()
for path in (provider_path, payload(provider, "body"), payload(provider, "depfile")):
    path.rename(hidden / path.name)
consumer_path = source / "nominal_consumer.py"
consumer_path.write_text("""import pycircuit as ac
from serial_methods.nominal_provider import Cell, Pair, Tag, NominalOwner
@ac.struct
class Decoded:
    value: Tag
@ac.struct
class Views:
    picked: ac.bits[32]
    saved: ac.bits[32]
    direct: ac.u8
    repeated: ac.bits[32]
    original: ac.bits[32]
@ac.module
def Decode(raw: ac.u8) -> Decoded:
    value, member = ac.enum_from_bits[Tag](raw)
    return Decoded(value=value)
@ac.module
def NominalTop(flag: ac.u1, a: ac.u8, b: ac.u8, ta: ac.u8, tb: ac.u8) -> Views:
    owner = NominalOwner()
    decoded_a = Decode(ta)
    decoded_b = Decode(tb)
    tag_a = decoded_a.value
    tag_b = decoded_b.value
    @ac.rule
    def run() -> Views:
        original = Pair(left=Cell(data=a, tag=tag_a), right=Cell(data=b, tag=tag_b))
        first = owner.assemble(flag, original, Cell(data=a, tag=tag_b))
        second = owner.assemble(flag, first.packet, Cell(data=b, tag=tag_a))
        return Views(picked=ac.concat(first.packet.left.data, ac.enum_to_bits(first.packet.left.tag), first.packet.right.data, ac.enum_to_bits(first.packet.right.tag)),
                     saved=ac.concat(first.saved.left.data, ac.enum_to_bits(first.saved.left.tag), first.saved.right.data, ac.enum_to_bits(first.saved.right.tag)),
                     direct=ac.enum_to_bits(first.direct),
                     repeated=ac.concat(second.packet.left.data, ac.enum_to_bits(second.packet.left.tag), second.packet.right.data, ac.enum_to_bits(second.packet.right.tag)),
                     original=ac.concat(original.left.data, ac.enum_to_bits(original.left.tag), original.right.data, ac.enum_to_bits(original.right.tag)))
    return run
""")
consumer = case / "consumer"
compile_unit(source, consumer_path, consumer, [provider])
assert not provider_path.exists() and not payload(provider, "body").exists()
published_consumer = snapshot(consumer)
consumer_text = consumer_path.read_text()
# Both rejections keep the pre-refactor source-kind diagnostics: a Pair where
# a Cell is required, and a same-shaped foreign nominal type.
for changed_text, diagnostic, located in (
    (
        consumer_text.replace("Cell(data=a, tag=tag_b))", "original)", 1),
        'loc("nominal_consumer.py":27:48): error: binding boundary hardware type mismatch',
        True,
    ),
    (
        consumer_text.replace("@ac.module\ndef NominalTop", "@ac.struct\nclass ForeignCell:\n    data: ac.u8\n    tag: Tag\n@ac.module\ndef NominalTop")
        .replace("Cell(data=a, tag=tag_b))", "ForeignCell(data=a, tag=tag_b))", 1),
        "error: struct constructor nominal type disagrees with destination",
        False,
    ),
):
    assert changed_text != consumer_text
    consumer_path.write_text(changed_text)
    rejected = cli("compile", "-c", consumer_path, "--source-root", source,
                   "--package-prefix", "serial_methods", "-o", consumer,
                   "-I", provider, accepted=False)
    text = rejected.stderr.strip()
    prefix = "pycircuit compile: native source compiler rejected the source: "
    if located:
        assert text == prefix + diagnostic, text
    else:
        # Its location names a private transport snapshot; pin the text only.
        assert text.startswith(prefix) and text.count("error:") == 1 and text.endswith(diagnostic), text
    assert snapshot(consumer) == published_consumer
consumer_path.write_text(consumer_text)
for path in (payload(provider, "body"), payload(provider, "depfile")):
    (hidden / path.name).rename(path)
top = "serial_methods.nominal_consumer.NominalTop"
units = (provider, consumer)
graph, before, final, replay = link_saved(units, top, case)
assert "gfir.if " in before.read_text() and "gfir.if " not in final.read_text()
assert "ac.enum.from_bits" in final.read_text()
assert "gfir.var " not in before.read_text(), "local payload updates create no storage"
protected_cases = protection_checks(graph, final, case / "protection", units, top)

for target in ("cpp", "verilog"):
    cli("emit", final, "--target", target, "-o", case / target)
rows = oracle_module.nominal_stimuli()
expected = oracle_module.nominal_expected(rows)
stimuli = case / "stimuli.txt"
stimuli.write_text("\n".join(rows) + "\n")
driver = case / "nominal.cpp"
driver.write_text((fixtures / "serial-method-public.cpp").read_text()
                  .replace("@WIDTH@", "8").replace("@DEFAULT_CHECKS@", "")
                  .replace("@INJECT@", "").replace("@PROBES@", ""))
cpp_manifest = json.loads((case / "cpp/generated.json").read_text())
cpp = [case / "cpp" / row["path"] for row in cpp_manifest["files"] if row["path"].endswith(".cpp")]
executable = case / "native"
run([args.cxx, "-std=c++20", "-pthread", "-DPYC_NOMINAL_JOIN", "-I" + str(repo / "include"),
     "-I" + str(case / "cpp"), driver, *cpp, runtime, "-o", executable])
traces = []
for workers in (1, 2):
    output = run([executable, workers, stimuli]).stdout
    trace = case / f"native-workers-{workers}.txt"
    trace.write_text(output)
    actual = [line for line in output.splitlines() if line.startswith("NOMINAL ")]
    oracle_module.check(actual, expected, str(trace))
    traces.append(trace)
rtl_manifest = json.loads((case / "verilog/generated.json").read_text())
rtl = [case / "verilog" / row["path"] for row in rtl_manifest["files"] if row["role"] == "rtl"]
rtl.sort(key=lambda path: (path.name != "design_top.sv", str(path)))
bench = case / "nominal.sv"
bench.write_text((fixtures / "serial-method-public.sv").read_text().replace("@WIDTH_MINUS_ONE@", "7")
                 .replace("@INJECT@", "").replace("@PROBES@", ""))
rtl_executable = case / "rtl"
run([args.iverilog, "-g2012", "-DPYC_NOMINAL_JOIN", "-s", "tb", "-o", rtl_executable,
     repo / "include/verilog/dff.v",
     repo / "include/verilog/dffe.v", *rtl, bench])
output = run([args.vvp, rtl_executable, "+stimuli=" + str(stimuli)]).stdout
trace = case / "rtl-four-state.txt"
trace.write_text(output)
oracle_module.check([line for line in output.splitlines() if line.startswith("NOMINAL ")], expected, str(trace))
summaries.append({"mode": "nominal-local-joins", "frames": len(rows),
                  "provider_python_unavailable": True,
                  "provider_body_unavailable_during_consumer_compile": True,
                  "structured_gfir_sha256": digest(before), "verified_final_sha256": digest(final),
                  "public_final_sha256": digest(final), "protected_failures": protected_cases})

dynamic_owners = ("count", "before", "after", "old_seen", "first_gate", "second_gate")
for mode, top_name in (("dynamic-independent", "IndependentTop"),
                       ("dynamic-atomic", "AtomicTop"),
                       ("dynamic-entry", "EntryTop")):
    case = scratch / mode
    case.mkdir()
    source = case / "source"
    source.mkdir()
    for filename in ("dynamic_provider.py", "dynamic_consumer.py"):
        shutil.copyfile(fixtures / "serial-method" / filename, source / filename)
    provider, parent = case / "provider", case / "parent"
    provider_path = source / "dynamic_provider.py"
    compile_unit(source, provider_path, provider)
    hidden = case / "unavailable-provider"
    hidden.mkdir()
    moved = (provider_path, payload(provider, "body"), payload(provider, "depfile"))
    for path in moved:
        path.rename(hidden / path.name)
    compile_unit(source, source / "dynamic_consumer.py", parent, (provider,))
    depfile = payload(parent, "depfile").read_text()
    assert str(payload(provider, "interface")) in depfile
    assert str(provider_path) not in depfile and str(payload(provider, "body")) not in depfile
    assert not provider_path.exists()
    for path in moved[1:]:
        (hidden / path.name).rename(path)
    units = (parent, provider)
    top = "serial_methods.dynamic_consumer." + top_name
    graph, before, final, replay = link_saved(units, top, case)
    assert any("ac.source.call " in payload(unit, "body").read_text() for unit in units)
    assert not re.search(r'\bgfir\.(?:var|method|rule|call|if)\b', final.read_text())
    protected_cases = protection_checks(graph, final, case / "protection", units, top)

    for target in ("cpp", "verilog"):
        cli("emit", final, "--target", target, "-o", case / target)

    provider_owner = json.loads((provider / "unit.json").read_text())["source"]
    parent_owner = json.loads((parent / "unit.json").read_text())["source"]
    provider_cpp = emitted_source_text(case / "cpp", provider_owner, "header")
    provider_rtl = emitted_source_text(case / "verilog", provider_owner, "rtl")
    parent_cpp = definition_text(
        emitted_source_text(case / "cpp", parent_owner, "header"), top_name, "cpp")
    parent_rtl = definition_text(
        emitted_source_text(case / "verilog", parent_owner, "rtl"), top_name, "verilog")
    native_instances = set(re.findall(
        r"(?m)^\s*std::shared_ptr<[^;\n]*::pyc_family_\w+<pyc_count>>\s+(pyc_instance_\w+);",
        parent_cpp))
    rtl_instances = set(re.findall(r"\b(pyc_instance_\w+)\s*\(", parent_rtl))
    assert native_instances == rtl_instances and len(native_instances) == 3
    sides = ("left", "right", "spectator")
    instance_names = {side: emitted_instance_name(native_instances, side) for side in sides}
    cpp_probes, rtl_probes, cpp_injection, rtl_injection = [], [], [], []
    sampling, layout = [], []
    sampling_groups = {}

    def collect_sampling(output, groups, native_owner, rtl_owner, header, rtl):
        native_indices = sorted(set(re.findall(
            r"std::array<bool, pyc_count> pyc_sampling_clock_(\d+)\{\};", header)), key=int)
        rtl_indices = sorted(set(re.findall(r"logic pyc_sampling_(\d+)_clock =", rtl)), key=int)
        assert native_indices == rtl_indices, (native_owner, native_indices, rtl_indices)
        groups[native_owner] = len(native_indices)
        for index in native_indices:
            output.append((f"{native_owner}->pyc_sampling_clock_{index}[0]",
                           f"{rtl_owner}.pyc_sampling_{index}_clock"))

    collect_sampling(sampling, sampling_groups, "family", "dut.dut", parent_cpp, parent_rtl)
    for side, tokens in zip(sides, (("lf", "ls"), ("rf", "rs"), ("sf", "ss")), strict=True):
        owner_type = ("CandidateEntryOwner" if mode == "dynamic-entry" else
                      "ManualOwner" if mode == "dynamic-atomic" and side != "spectator"
                      else "AutonomousOwner")
        header = definition_text(provider_cpp, owner_type, "cpp")
        rtl = definition_text(provider_rtl, owner_type, "verilog")
        native_states = set(re.findall(
            r"(?m)^\s*std::shared_ptr<gfsim::collection_storage<[^;\n]+>>\s+(pyc_instance_\w+)_state;",
            header))
        rtl_states = set(re.findall(r"\b(?:dff|dffe)\b[^\n]*\s+(pyc_instance_\w+)\s*\(", rtl))
        assert native_states == rtl_states and len(native_states) == len(dynamic_owners)
        names = {owner: emitted_instance_name(native_states, owner) for owner in dynamic_owners}
        native_owner = "family->" + instance_names[side]
        rtl_owner = "dut.dut." + instance_names[side]
        for owner in dynamic_owners:
            stem = names[owner]
            cpp_probes.append(f"probe(*{native_owner}->{stem}_state);")
            rtl_probes.append(f'$write(" %b %b", {rtl_owner}.{stem}.q_current, '
                              f'{rtl_owner}.{stem}.managed.clock_current);')
            layout.append({"instance": side, "state": owner, "native": native_owner + "->" + stem,
                           "rtl": rtl_owner + "." + stem})
        for owner, token in zip(("first_gate", "second_gate"), tokens, strict=True):
            stem = names[owner]
            cpp_injection.append(f"inject<1>(*{native_owner}->{stem}_state, "
                                 f"{native_owner}->{stem}_q, {token});")
            rtl_injection.append(f"{rtl_owner}.{stem}.q_current = wire_bit({token});")
        collect_sampling(sampling, sampling_groups, native_owner, rtl_owner, header, rtl)
    # The parent atomic batch shares one sampled edge across its two manual
    # children. Each child storage's own clock history is still probed above.
    atomic = mode == "dynamic-atomic"
    expected_groups = {"family": int(atomic)}
    expected_groups.update({
        "family->" + instance_names[side]: int(not atomic or side == "spectator")
        for side in sides
    })
    assert sampling_groups == expected_groups
    cpp_probes.append('std::cout << " H";')
    rtl_probes.append('$write(" H");')
    for native, rtl in sampling:
        cpp_probes.append(f"std::cout << ' ' << {native};")
        rtl_probes.append(f'$write(" %b", {rtl});')
    cpp_originals, probe, visibility = prepare_native_probe(case)
    driver, bench = case / "driver.cpp", case / "tb.sv"
    for output, template, injection, probes in (
            (driver, "serial-method-dynamic.cpp", cpp_injection, cpp_probes),
            (bench, "serial-method-dynamic.sv", rtl_injection, rtl_probes)):
        text = (fixtures / template).read_text().replace("@INJECT@", "\n".join(injection))
        text = text.replace("@PROBES@", "\n".join(probes))
        assert "@INJECT@" not in text and "@PROBES@" not in text
        output.write_text(text)
    rows = (oracle_module.dynamic_entry_stimuli() if mode == "dynamic-entry"
            else oracle_module.dynamic_stimuli())
    stimuli = case / "stimuli.txt"
    stimuli.write_text("\n".join(rows) + "\n")
    receipt = json.loads((probe / "generated.json").read_text())
    cpp = [probe / row["path"] for row in receipt["files"] if row["path"].endswith(".cpp")]
    executable = case / "native-runner"
    run([args.cxx, "-std=c++20", "-pthread", "-I" + str(repo / "include"),
         "-I" + str(probe), driver, *cpp, runtime, "-o", executable])
    traces = []
    for workers in (1, 2):
        trace = case / f"native-workers-{workers}.txt"
        trace.write_text(run([executable, workers, stimuli]).stdout)
        traces.append(trace)
    assert traces[0].read_bytes() == traces[1].read_bytes()
    receipt = json.loads((case / "verilog/generated.json").read_text())
    rtl = [case / "verilog" / row["path"] for row in receipt["files"] if row["role"] == "rtl"]
    rtl.sort(key=lambda path: (path.name != "design_top.sv", str(path)))
    rtl_executable = case / "rtl-runner"
    run([args.iverilog, "-g2012", "-s", "tb", "-o", rtl_executable,
         repo / "include/verilog/dff.v",
         repo / "include/verilog/dffe.v", *rtl, bench])
    trace = case / "rtl-four-state.txt"
    trace.write_text(run([args.vvp, rtl_executable, "+stimuli=" + str(stimuli)]).stdout)
    traces.append(trace)
    oracle = [sys.executable, oracle_path, "--stimuli", stimuli, "--mode", mode,
              "--sampling-count", len(sampling)]
    for trace in traces[:2]:
        oracle.extend(("--native-trace", trace))
    oracle.extend(("--trace", traces[2]))
    run(oracle)
    common = [[line for line in trace.read_text().splitlines()
               if line.startswith(("PRE ", "POST "))] for trace in traces]
    assert common[0] == common[1] == common[2]
    assert snapshot(case / "cpp") == cpp_originals
    summaries.append({"mode": mode, "width": 7, "frames": len(rows),
                      "provider_python_unavailable": True,
                      "provider_body_unavailable_during_consumer_compile": True,
                      "structured_gfir_sha256": digest(before), "verified_final_sha256": digest(final),
                      "public_final_sha256": digest(final), "replay_final_sha256": digest(replay),
                      "native_probe": "access-only headers; real gate Q stimulus only",
                      "visibility": visibility, "generated_cpp_originals_preserved": True,
                      "probe_layout": layout, "sampling_probes": sampling,
                      "protected_failures": protected_cases})

# The candidate content receipt enumerates a git checkout. A plain source tree
# that is not inside a work tree records that fact instead of failing the
# closure gate after every execution check has already passed.
checkout = subprocess.run(["git", "rev-parse", "--is-inside-work-tree"], cwd=repo,
                          capture_output=True, text=True).stdout.strip() == "true"
candidate_files, candidate_head = {}, None
if checkout:
    tracked = subprocess.run(["git", "ls-files", "-co", "--exclude-standard", "-z"],
                             cwd=repo, capture_output=True, check=True).stdout
    candidate_files = {name.decode(): digest(repo / name.decode())
                       for name in sorted(set(tracked.split(b"\0"))) if name and (repo / name.decode()).is_file()}
    candidate_head = subprocess.run(["git", "rev-parse", "HEAD"], cwd=repo,
                                    capture_output=True, text=True, check=True).stdout.strip()
(scratch / "receipt.json").write_text(json.dumps({
    "scope": "public Method execution: nominal local joins, ordinary results and dynamic sampled atomicity",
    "cases": summaries, "candidate_head": candidate_head,
    "candidate_checkout": "git work tree" if checkout else
    "not a git work tree: candidate files were not enumerated", "candidate_content_sha256": hashlib.sha256(
        json.dumps(candidate_files, sort_keys=True).encode()).hexdigest(),
    "candidate_files": candidate_files,
    "tools": {str(Path(tool).resolve()): digest(Path(tool).resolve()) for tool in
           (args.source_compiler, args.linker, args.emitter, args.optimizer)},
    "artifact_sha256": {path.relative_to(scratch).as_posix(): digest(path)
                     for path in sorted(scratch.rglob("*")) if path.is_file()}
}, indent=2) + "\n")
print("serial Method public closure passed: native workers1/2 and actual four-state RTL")
