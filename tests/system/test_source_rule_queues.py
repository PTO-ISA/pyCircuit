"""Independent Rule Queue behavior through the existing closed-System harness.

Expected tokens and epochs are hand-derived from the source schedule. No DUT
names, FIFO metadata representation, lowering facts or compiler logs form the
oracle. These tests deliberately use implicit admission only.
"""

from __future__ import annotations

import ast
import hashlib
import json
import re
import shutil

import pytest
from test_source_map import _origin
from test_source_system_execution import (
    FIXTURE,
    _assert_closed_observation_identities,
    _bundle,
    _cli,
    _compile,
    _install,
    _ok,
    _records,
    _run,
)

pytestmark = pytest.mark.system


def _refine_queues(tmp_path, name, top, *units):
    graph = tmp_path / (name + "-gfir")
    _ok(
        _cli(
            "link",
            "--ir",
            "structured",
            "--target",
            "gfir",
            *(str(unit) for unit in units),
            "--top",
            top,
            "-o",
            str(graph),
        )
    )
    assembly = graph / "design.gfir.mlir"
    compact = assembly.read_bytes()
    assert b"gfir.call" in compact and b"gfir.rule" in compact
    final = tmp_path / (name + ".ac")
    _ok(_cli("link", "--from-gfir", str(graph), "--target", "final", "-o", str(final)))
    assert assembly.read_bytes() == compact
    assert "ac.queue_wiring" in final.read_text()
    return final


def _program(tmp_path, top, latency=1):
    source = tmp_path / "rule queue sources"
    source.mkdir()
    for filename in ("rule_queue_provider.py", "rule_queue_bench.py"):
        shutil.copy2(FIXTURE / filename, source)
    provider_source = source / "rule_queue_provider.py"
    provider_source.write_text(
        provider_source.read_text().replace("latency=1", f"latency={latency}")
    )
    provider = tmp_path / "queue provider"
    consumer = tmp_path / "queue consumer"
    _ok(_compile(source, "rule_queue_provider.py", provider, ir="sac"))
    receipt = json.loads((provider / "unit.json").read_text())
    body = provider / receipt["files"]["body"]
    hidden = tmp_path / "unavailable queue provider body.sac.mlir"
    # Publication must carry resource identity and effect requirements. A
    # consumer cannot repair an incomplete interface by reading provider code.
    provider_source.unlink()
    body.rename(hidden)
    try:
        _ok(_compile(source, "rule_queue_bench.py", consumer, [provider], ir="sac"))
    finally:
        hidden.rename(body)
    return _refine_queues(
        tmp_path,
        "rule-queue-system",
        f"checks.rule_queue_bench.{top}",
        provider,
        consumer,
    )


def _execute(final, tmp_path, cycles, expected, identity_check=None):
    digest = hashlib.sha256(final.read_bytes()).hexdigest()
    transcripts = []
    manifests = {}
    for target in ("cpp", "verilog"):
        target_root = tmp_path / ("rule-queue-" + target)
        target_root.mkdir()
        binary = _bundle(final, target_root, target)
        manifests[target] = json.loads(
            (target_root / target / "generated.json").read_text()
        )
        for workers in (1, 2) if target == "cpp" else (1,):
            arguments = (
                ["--cycles", str(cycles), "--workers", str(workers)]
                if target == "cpp"
                else [f"+cycles={cycles}"]
            )
            rows = _records(_ok(_run([str(binary), *arguments], timeout=30)))
            results = [row for row in rows if row["kind"] == "result"]
            assert len(results) == 1 and results[0]["status"] == "TERMINATED"
            assert int(results[0]["epoch_time"]) == 2 * cycles
            logs = [row for row in rows if row["kind"] == "log"]
            assert {row["spec"]["event"] for row in logs} == set(expected)
            for name, samples in expected.items():
                actual = [row for row in logs if row["spec"]["event"] == name]
                assert [
                    (
                        int(row["evaluation_epoch"]),
                        tuple(int(value["value"]) for value in row["values"]),
                    )
                    for row in actual
                ] == sorted(
                    [
                        (2 * cycle + edge, (cycle, token))
                        for cycle, token in samples
                        for edge in (0, 1)
                    ],
                    key=lambda sample: sample[0],
                )
                assert all(
                    int(row["commit_epoch"]) == int(row["evaluation_epoch"]) + 1
                    for row in actual
                )
            # Exact nonempty samples prevent a blocked or missing Rule from
            # passing by simply publishing no observations.
            assert sum(len(samples) for samples in expected.values()) > 0
            if identity_check:
                generated = target_root / target
                maps = {}
                for item in manifests[target]["files"]:
                    if item["role"] == "source-map":
                        entry = json.loads((generated / item["path"]).read_text())
                        maps[entry["source"]["path"]] = entry["origins"]
                identity_check(rows, maps)
            else:
                _assert_closed_observation_identities(rows)
            transcripts.append([row for row in rows if row["kind"] != "result"])
    assert transcripts[0] == transcripts[1] == transcripts[2]
    assert manifests["cpp"]["entry"] == manifests["verilog"]["entry"]
    assert hashlib.sha256(final.read_bytes()).hexdigest() == digest


def _body(index):
    return ("field", "body"), ("index", index)


def _assert_origin(maps, operation, symbol, *components):
    filename = symbol.split(".")[-2] + ".py"
    node = ast.parse((FIXTURE / filename).read_text())
    for kind, value in components:
        node = getattr(node, value) if kind == "field" else node[value]
    start = f"{node.lineno}:{node.col_offset + 1}"
    span = start
    if operation == "ac.observe":
        end_line = "" if node.end_lineno == node.lineno else str(node.end_lineno)
        span += f" to {end_line}:{node.end_col_offset + 1}"
    assert {
        "operation": operation,
        "origin": _origin(symbol, components),
        "location": f'loc("{filename}":{span})',
    } in maps[filename]


def _assert_observation_roles(rows, entry, expected):
    registrations = {}
    sites = {}
    for row in rows:
        if row["kind"] == "result":
            continue
        role = (row["spec"]["event"], row["instance"])
        rule, ordinal = expected[role]
        registration = json.loads(row["registration"])
        assert registration["site"]["definition"] == entry
        site = json.loads(row["site"])
        assert site["ordinal"] == ordinal and site["invocation"] == []
        assert (
            registrations.setdefault(rule, row["registration"]) == row["registration"]
        )
        assert sites.setdefault(role, row["site"]) == row["site"]
    assert len(set(registrations.values())) == len(registrations)
    assert sites.keys() == expected.keys()


def _assert_feedback_observation_identities(rows, maps):
    bench = "checks.rule_queue_feedback_bench.ExerciseBranchJoinedFeedback"
    provider = "checks.rule_queue_feedback_provider.BranchJoinedFeedback"
    _assert_origin(maps, "ac.instance", bench, *_body(2), *_body(1), ("field", "value"))
    _assert_origin(maps, "ac.rule", bench, *_body(2), *_body(3))
    _assert_origin(maps, "ac.rule", bench, *_body(2), *_body(4))
    _assert_origin(maps, "ac.observe", provider, *_body(2), *_body(4), *_body(2))
    _assert_origin(maps, "ac.observe", bench, *_body(2), *_body(4), *_body(1))
    _assert_observation_roles(
        rows,
        bench,
        {
            ("queue feedback visited", "root/owner"): ("step", 0),
            ("queue feedback retired", "root"): ("receive", 0),
        },
    )


def _assert_flattened_source_is_authenticated(final, directory):
    text = final.read_text()
    reference = re.compile(r"ac.source_site = array<i32: [0-9]+, [0-9]+, [0-9]+>")
    span = re.compile(
        r"(end_column = )([0-9]+)( : i64, end_line = [0-9]+ : i64, "
        r'line = [0-9]+ : i64, path = "rule_queue_feedback_provider.py")'
    )
    for name, changed in (
        (
            "reference",
            reference.subn("ac.source_site = array<i32: 2147483647, 0, 0>", text),
        ),
        ("extent", span.subn(lambda m: m[1] + str(int(m[2]) - 1) + m[3], text)),
    ):
        altered, count = changed
        assert count == 1
        raw = directory / f"altered-{name}.ac"
        raw.write_text(altered)
        result = _run(
            [
                str(_install() / "bin/pycircuit-opt"),
                "--ac-verify-hardware",
                str(raw),
                "-o",
                str(directory / "unexpected-output.ac"),
            ]
        )
        assert result.returncode != 0
        assert (
            "flattened effect span must equal its authored source reference"
            in result.stderr
        )


@pytest.mark.parametrize("latency", [1, 3], ids=["available", "delayed"])
def test_rule_queue_full_replacement_uses_old_head_and_actual_latency(
    tmp_path, latency
):
    final = _program(tmp_path, "ExerciseRuleQueue", latency)
    expected = (
        {"queue replaced": [(2, 10), (3, 20)], "queue taken": [(4, 21)]}
        if latency == 1
        else {"queue replaced": [(3, 10)], "queue taken": [(6, 21)]}
    )
    _execute(final, tmp_path, 8, expected)


def test_rule_queue_resources_and_nested_guards_share_one_atomic_path(tmp_path):
    final = _program(tmp_path, "ExerciseAtomicQueuePaths")
    _execute(
        final,
        tmp_path,
        7,
        {
            "queue atomic exchange": [(4, 11)],
            "queue selected path": [(5, 18)],
        },
    )


@pytest.mark.parametrize("direction", ["pop", "push"])
@pytest.mark.parametrize("separate_rules", [False, True], ids=["one-path", "two-rules"])
def test_rule_queue_same_physical_port_conflicts_reject(
    tmp_path, direction, separate_rules
):
    source = tmp_path / "queue conflict sources"
    source.mkdir()
    effect = "tokens.pop()" if direction == "pop" else "tokens.push(7)"
    body = (
        f"    @ac.rule\n    def first() -> None:\n        {effect}\n"
        f"    @ac.rule\n    def second() -> None:\n        {effect}\n"
        if separate_rules
        else f"    @ac.rule\n    def repeated() -> None:\n        {effect}\n"
        f"        {effect}\n"
    )
    (source / "conflict.py").write_text(
        "import pycircuit as ac\n@ac.system\ndef QueueConflict():\n"
        "    tokens = ac.queue[ac.u8](depth=2, latency=1)\n" + body
    )
    unit = tmp_path / "queue conflict unit"
    _ok(_compile(source, "conflict.py", unit, ir="sac"))
    # Actual-owner conflicts are decided after the complete unit closure links.
    final = tmp_path / "conflict.ac"
    final.write_text("preserve prior output\n")
    result = _cli(
        "link",
        "--ir",
        "structured",
        "--target",
        "final",
        str(unit),
        "--top",
        "checks.conflict.QueueConflict",
        "-o",
        str(final),
    )
    assert result.returncode != 0
    assert final.read_text() == "preserve prior output\n"
    diagnostic = result.stdout + result.stderr
    messages = " ".join(
        line.split("error:", 1)[1]
        for line in diagnostic.lower().splitlines()
        if "error:" in line
    )
    assert "queue" in messages and "conflict" in messages, diagnostic


def _branch_joined_feedback_program(tmp_path, depth, latency):
    source = tmp_path / "branch feedback sources"
    source.mkdir()
    provider_name = "rule_queue_feedback_provider.py"
    bench_name = "rule_queue_feedback_bench.py"
    for filename in (provider_name, bench_name):
        shutil.copy2(FIXTURE / filename, source)
    provider_source = source / provider_name
    text = provider_source.read_text()
    original = "feedback = ac.queue[LoopItem](depth=1, latency=1)"
    assert text.count(original) == 1
    provider_source.write_text(
        text.replace(
            original, f"feedback = ac.queue[LoopItem](depth={depth}, latency={latency})"
        )
    )
    provider = tmp_path / "branch feedback provider"
    consumer = tmp_path / "branch feedback consumer"
    _ok(_compile(source, provider_name, provider, ir="sac"))
    receipt = json.loads((provider / "unit.json").read_text())
    body = provider / receipt["files"]["body"]
    hidden = tmp_path / "unavailable feedback provider body.sac.mlir"
    provider_source.unlink()
    body.rename(hidden)
    try:
        _ok(_compile(source, bench_name, consumer, [provider], ir="sac"))
    finally:
        hidden.rename(body)
    return _refine_queues(
        tmp_path,
        "branch-feedback-system",
        "checks.rule_queue_feedback_bench.ExerciseBranchJoinedFeedback",
        provider,
        consumer,
    )


@pytest.mark.parametrize(
    "depth,latency", [(1, 1), (2, 3)], ids=["full-single-slot", "delayed-two-slots"]
)
def test_rule_queue_branch_pop_then_joined_push_preserves_replacement(
    tmp_path, depth, latency
):
    final = _branch_joined_feedback_program(tmp_path, depth, latency)
    if (depth, latency) == (1, 1):
        _assert_flattened_source_is_authenticated(final, tmp_path)
    # Independent old-Q schedules: three ingress values10/11/12 each need two
    # increments before retirement. Every push becomes available after the
    # feedback Queue's actual latency; no same-edge empty bypass is permitted.
    # Depth1 replaces its full feedback head at cycles2/5/8. Depth2/latency3
    # fills with the first two arrivals, then replaces full heads at cycles4/5.
    expected = (
        {
            "queue feedback visited": [
                (1, 10),
                (2, 11),
                (3, 12),
                (4, 11),
                (5, 12),
                (6, 13),
                (7, 12),
                (8, 13),
                (9, 14),
            ],
            "queue feedback retired": [(4, 12), (7, 13), (10, 14)],
        }
        if (depth, latency) == (1, 1)
        else {
            "queue feedback visited": [
                (1, 10),
                (2, 11),
                (4, 11),
                (5, 12),
                (7, 12),
                (8, 13),
                (9, 12),
                (12, 13),
                (15, 14),
            ],
            "queue feedback retired": [(8, 12), (9, 13), (16, 14)],
        }
    )
    _execute(final, tmp_path, 18, expected, _assert_feedback_observation_identities)


@pytest.mark.parametrize(
    "depth,latency", [(1, 1), (2, 3)], ids=["raw-full-replacement", "raw-delayed-head"]
)
def test_rule_queue_raw_bound_pop_preserves_full_replacement(tmp_path, depth, latency):
    source = tmp_path / "raw-bound queue source"
    source.mkdir()
    name = "rule_queue_raw_bound_bench.py"
    text = (FIXTURE / name).read_text()
    assert text.count("depth=1, latency=1") == 1
    (source / name).write_text(
        text.replace("depth=1, latency=1", f"depth={depth}, latency={latency}")
    )
    unit = tmp_path / "raw-bound queue unit"
    _ok(_compile(source, name, unit, ir="sac"))
    final = _refine_queues(
        tmp_path,
        "raw-bound-queue-system",
        "checks.rule_queue_raw_bound_bench.ExerciseRawBoundQueue",
        unit,
    )
    # The raw out_ready boundary is independent traffic policy, with no Rule
    # pop claim. Full same-edge replacement is permitted only for an actually
    # eligible old head; a latency3 full waiting head at cycle5 grants nothing.
    expected = (
        {
            "queue raw-bound pushed": [(0, 10), (3, 13), (4, 14), (5, 15)],
            "queue raw-bound retired": [(3, 10), (4, 13), (5, 14), (6, 15)],
        }
        if (depth, latency) == (1, 1)
        else {
            "queue raw-bound pushed": [(0, 10), (1, 11), (3, 13), (4, 14)],
            "queue raw-bound retired": [(3, 10), (4, 11), (6, 13), (7, 14)],
        }
    )
    _execute(final, tmp_path, 9, expected)


def _assert_hierarchy_observation_identities(rows, maps):
    bench = "checks.rule_queue_hierarchy_bench.ExerciseQueueHierarchy"
    provider = "checks.rule_queue_hierarchy_provider.HierarchyQueue"

    _assert_origin(maps, "ac.rule", provider, *_body(1), *_body(6))
    _assert_origin(
        maps, "ac.observe", provider, *_body(1), *_body(6), *_body(0), *_body(1)
    )
    expected = {}
    for side, callable_index in (("left", 4), ("right", 5)):
        rule = (*_body(2), *_body(callable_index))
        _assert_origin(maps, "ac.rule", bench, *rule)
        _assert_origin(maps, "ac.observe", bench, *rule, *_body(1), *_body(1))
        expected["queue hierarchy local", f"root/{side}/child"] = (f"local {side}", 0)
        expected[f"queue hierarchy parent {side}", "root"] = (f"parent {side}", 0)
    # Both receivers report through the root. Their original token streams
    # independently identify the two selected Rules in the runtime trace.
    with_receiver = []
    for row in rows:
        if row.get("spec", {}).get("event") == "queue hierarchy parent":
            token = int(row["values"][1]["value"])
            side = "left" if token < 30 else "right"
            event = f"queue hierarchy parent {side}"
            row = {**row, "spec": {**row["spec"], "event": event}}
        with_receiver.append(row)
    _assert_observation_roles(with_receiver, bench, expected)


def test_rule_queue_two_actual_instances_route_cross_level_pop_credit(tmp_path):
    source = tmp_path / "hierarchical queue sources"
    source.mkdir()
    provider_name = "rule_queue_hierarchy_provider.py"
    bench_name = "rule_queue_hierarchy_bench.py"
    for name in (provider_name, bench_name):
        shutil.copy2(FIXTURE / name, source)
    provider = tmp_path / "hierarchical queue provider"
    consumer = tmp_path / "hierarchical queue consumer"
    _ok(_compile(source, provider_name, provider, ir="sac"))
    receipt = json.loads((provider / "unit.json").read_text())
    body = provider / receipt["files"]["body"]
    hidden = tmp_path / "unavailable hierarchy provider body.sac.mlir"
    (source / provider_name).unlink()
    body.rename(hidden)
    try:
        _ok(_compile(source, bench_name, consumer, [provider], ir="sac"))
    finally:
        hidden.rename(body)
    final = _refine_queues(
        tmp_path,
        "hierarchical-queue-system",
        "checks.rule_queue_hierarchy_bench.ExerciseQueueHierarchy",
        provider,
        consumer,
    )
    consumer_files = json.loads((consumer / "unit.json").read_text())["files"]
    assert "UnselectedQueueHierarchy" in (consumer / consumer_files["body"]).read_text()
    assert "UnselectedQueueHierarchy" not in final.read_text()
    # Each physical Queue receives six values. Its local Rule drains on even
    # cycles and its ancestor Rule drains on odd cycles, using the same old-Q
    # u1 selector. All five pushes after cycle0 must replace a full old head.
    # Both instances share a definition but retain independent token streams.
    _execute(
        final,
        tmp_path,
        8,
        {
            "queue hierarchy local": [
                (2, 11),
                (2, 31),
                (4, 13),
                (4, 33),
                (6, 15),
                (6, 35),
            ],
            "queue hierarchy parent": [
                (1, 10),
                (1, 30),
                (3, 12),
                (3, 32),
                (5, 14),
                (5, 34),
            ],
        },
        _assert_hierarchy_observation_identities,
    )


def _assert_conditional_exchange_identities(rows, maps):
    bench = "checks.rule_queue_exchange_bench.ExerciseConditionalQueueExchange"
    provider = "checks.rule_queue_exchange_provider.ConditionalQueueExchange"

    _assert_origin(maps, "ac.instance", bench, *_body(2), *_body(2), ("field", "value"))
    _assert_origin(maps, "ac.rule", bench, *_body(2), *_body(3))
    events = ("queue conditional first", "queue conditional second")
    for ordinal in range(len(events)):
        _assert_origin(
            maps, "ac.observe", provider, *_body(1), *_body(3), *_body(3 + ordinal)
        )
    _assert_observation_roles(
        rows,
        bench,
        {
            (event, "root/owner"): ("run", ordinal)
            for ordinal, event in enumerate(events)
        },
    )


@pytest.mark.parametrize("latency", [1, 3], ids=["both-full", "both-delayed"])
def test_rule_queue_conditional_two_queue_exchange_is_atomic(tmp_path, latency):
    source = tmp_path / "conditional queue exchange sources"
    source.mkdir()
    provider_name = "rule_queue_exchange_provider.py"
    bench_name = "rule_queue_exchange_bench.py"
    for name in (provider_name, bench_name):
        shutil.copy2(FIXTURE / name, source)
    provider_source = source / provider_name
    text = provider_source.read_text()
    assert text.count("depth=1, latency=1") == 2
    provider_source.write_text(
        text.replace("depth=1, latency=1", f"depth=1, latency={latency}")
    )
    provider = tmp_path / "conditional queue exchange provider"
    consumer = tmp_path / "conditional queue exchange consumer"
    _ok(_compile(source, provider_name, provider, ir="sac"))
    receipt = json.loads((provider / "unit.json").read_text())
    body = provider / receipt["files"]["body"]
    hidden = tmp_path / "unavailable exchange provider body.sac.mlir"
    provider_source.unlink()
    body.rename(hidden)
    try:
        _ok(_compile(source, bench_name, consumer, [provider], ir="sac"))
    finally:
        hidden.rename(body)
    final = _refine_queues(
        tmp_path,
        "conditional-queue-exchange-system",
        "checks.rule_queue_exchange_bench.ExerciseConditionalQueueExchange",
        provider,
        consumer,
    )
    # Old heads start at10/40. Odd selected cycles increment each side; even
    # cycles swap the old heads before adding1/2. Every replacement restarts
    # both actual eligibility delays, so latency3 admits only every third cycle.
    samples = (
        [
            (1, 10, 40),
            (2, 42, 11),
            (3, 43, 13),
            (4, 15, 44),
            (5, 16, 46),
            (6, 48, 17),
            (7, 49, 19),
        ]
        if latency == 1
        else [(3, 10, 40), (6, 42, 11), (9, 43, 13), (12, 15, 44), (15, 16, 46)]
    )
    _execute(
        final,
        tmp_path,
        8 if latency == 1 else 17,
        {
            "queue conditional first": [(cycle, first) for cycle, first, _ in samples],
            "queue conditional second": [
                (cycle, second) for cycle, _, second in samples
            ],
        },
        _assert_conditional_exchange_identities,
    )
