"""Keep module references and Method boundaries through a hierarchy link.

GFSIM stage 2A. `pycircuit-link --preserve-hierarchy` must produce a package
that carries `gfir.hierarchy`, reference formals, instance actuals and
reference calls, and that package must bind again from disk alone. The native
tools are called directly, so the default Python link route stays as it was.

On success the driver prints one line per finding and exits 0. Any failed
expectation raises with the command log of `commands.json` beside it.
"""

import argparse
import hashlib
import json
import os
import re
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

# name: (root, units, modules in a default link, modules kept by a hierarchy link)
CASES = {
    "sibling_aliases": ("SiblingAliases", ("sibling_aliases", "bench"), 1, 4),
    "sibling_atomic": ("SiblingAtomic", ("sibling_atomic", "bench"), 1, 5),
    # Beyond the two cases the plan names: a design without references, a
    # System built from three units, and a reference-bearing module with a
    # data output.
    "hello_counter": ("HelloCounter", ("hello_counter",), 1, 1),
    "sibling_calls": ("SiblingCalls", ("counter", "clients", "sibling_calls"), 1, 4),
    "sibling_transitive": ("SiblingTransitive", ("sibling_transitive", "bench"), 1, 4),
}

COUNTER = """\
# ruff: noqa: F823, F841 -- captured Module state is compiler-owned.
import pycircuit as ac


@ac.module
def Counter():  # noqa: N802
    count: ac.u8 = 0

    @ac.method
    def increment() -> None:
        count = count + 1
"""

# The front-end accepts a reference that a Rule selects at run time; the link
# is the one that refuses it.
RUNTIME_SELECT = (
    COUNTER
    + """\


@ac.module
def Bench():  # noqa: N802
    first = Counter()
    second = Counter()
    sel: ac.u1 = 0

    @ac.rule
    def step() -> None:
        if sel:
            target = first
        else:
            target = second
        target.increment()
"""
)

ROOT_FORMALS = (
    COUNTER
    + """\


@ac.module
def Bench(counter: Counter):  # noqa: N802
    @ac.rule
    def step() -> None:
        counter.increment()
"""
)

# Integer specialization is decided per instance. A formal cannot name one.
INTEGER_TARGET = """\
# ruff: noqa: F823, F841 -- captured Module state is compiler-owned.
import pycircuit as ac


@ac.module
def Wide(*, STEP: int = 3):  # noqa: N802
    count: ac.bits[STEP] = 0

    @ac.method
    def increment() -> None:
        count = count + 1


@ac.module
def Picker(counter: Wide):  # noqa: N802
    @ac.rule
    def step() -> None:
        counter.increment()


@ac.module
def Bench():  # noqa: N802
    wide = Wide()
    Picker(wide)
"""

# The receiver's own Rule writes the state that the borrowed Method writes.
# The link clones both and publishes only after the package binds.
WRITER_CONFLICT = """\
# ruff: noqa: F823, F841 -- captured Module state is compiler-owned.
import pycircuit as ac


@ac.module
def Counter():  # noqa: N802
    count: ac.u8 = 0

    @ac.rule
    def tick() -> None:
        count = count + 1

    @ac.method
    def clear() -> None:
        count = 0


@ac.module
def Picker(counter: Counter):  # noqa: N802
    @ac.rule
    def step() -> None:
        counter.clear()


@ac.module
def Bench():  # noqa: N802
    counter = Counter()
    Picker(counter)
"""

STORED_REFERENCE = (
    COUNTER
    + """\


@ac.module
def Bench():  # noqa: N802
    first = Counter()
    keep: Counter = first

    @ac.rule
    def step() -> None:
        first.increment()
"""
)

REBOUND_REFERENCE = (
    COUNTER
    + """\


@ac.module
def Picker(first: Counter, second: Counter):  # noqa: N802
    @ac.rule
    def step() -> None:
        first = second
        first.increment()


@ac.module
def Bench():  # noqa: N802
    first = Counter()
    Picker(first, first)
"""
)

READER = """\
# ruff: noqa: F823, F841 -- captured Module state is compiler-owned.
import pycircuit as ac


@ac.module
def Counter():  # noqa: N802
    count: ac.u8 = 0

    @ac.method
    def read() -> ac.u8:
        return count
"""

# A Method calls through a module reference; a Rule of the root reaches it.
# The hierarchy link must retain the borrowed receiver in the Method.
METHOD_BORROWED = (
    READER
    + """\


@ac.module
def Relay(other: Counter):  # noqa: N802
    @ac.method
    def peek() -> ac.u8:
        return other.read()


@ac.system
def Bench():  # noqa: N802
    ctr = Counter()
    relay = Relay(ctr)

    @ac.rule
    def see() -> None:
        ac.log("info", "value", relay.peek())
"""
)

# The same call through an instance the Method's module owns.
METHOD_OWNED = (
    READER
    + """\


@ac.module
def Holder():  # noqa: N802
    child = Counter()

    @ac.method
    def inspect() -> ac.u8:
        return child.read()


@ac.system
def Bench():  # noqa: N802
    owned = Holder()

    @ac.rule
    def see() -> None:
        ac.log("info", "value", owned.inspect())
"""
)


def first_error(text):
    for line in text.splitlines():
        if "error:" in line:
            return line.strip()
    return ""


def check_nested_call(text, method, receiver):
    """The read must stay inside its Method, including after a fresh read."""
    signature = f"    gfir.method @{method}() -> (!ac.bits<8>) {{"
    assert text.count(signature) == 1, signature
    body = text.split(signature, 1)[1].split("\n    }", 1)[0]
    read = f'gfir.call {receiver}["read"]() : () -> !ac.bits<8>'
    assert body.count(read) == 1 and text.count(read) == 1, (read, body)
    assert text.count(f'["{method}"]()') == 1 and module_count(text) == 3


def module_count(text):
    return len(re.findall(r"^  gfir\.module @", text, re.M))


def check_bundle(output, root, definitions):
    bundle = json.loads(output)
    assert bundle["layout"] == "split-files"
    assert bundle["root_cpp_name"].endswith("::" + root)
    assert len(bundle["compile_order"]) == definitions + 1  # plus system.cpp


def symbol(text, suffix):
    found = re.search(r"gfir\.module @(\S+?" + re.escape(suffix) + r")\(", text)
    assert found, f"no module ending in {suffix}"
    return found.group(1)


def replace_once(text, old, new):
    assert (
        text.count(old) == 1
    ), f"expected exactly one {old!r}, found {text.count(old)}"
    return text.replace(old, new)


def main():
    parser = argparse.ArgumentParser()
    for option in ("repo", "source-compiler", "linker", "opt", "emitter", "scratch"):
        parser.add_argument("--" + option, required=True)
    args = parser.parse_args()
    repo = Path(args.repo).resolve()
    scratch = Path(args.scratch).resolve()
    if scratch.exists():
        shutil.rmtree(scratch)
    scratch.mkdir(parents=True)
    env = dict(
        os.environ,
        PYTHONPATH=str(repo / "python"),
        PYTHONDONTWRITEBYTECODE="1",
        PYCIRCUIT_SOURCE_COMPILER=args.source_compiler,
        PYCIRCUIT_LINKER=args.linker,
        PYCIRCUIT_EMITTER=args.emitter,
        PYCIRCUIT_OPT=args.opt,
    )
    commands = []

    def run(command, cwd=None, expect=0):
        command = [str(part) for part in command]
        result = subprocess.run(
            command,
            cwd=str(cwd or repo),
            env=env,
            text=True,
            capture_output=True,
            timeout=300,
        )
        commands.append(
            {
                "command": command,
                "cwd": str(cwd or repo),
                "exit_status": result.returncode,
                "stdout": result.stdout,
                "stderr": result.stderr,
            }
        )
        (scratch / "commands.json").write_text(json.dumps(commands, indent=2) + "\n")
        if expect is not None:
            if expect == "nonzero":
                assert result.returncode != 0, commands[-1]
            else:
                assert result.returncode == expect, commands[-1]
        return result

    def cli(*options):
        return run([sys.executable, "-m", "pycircuit.cli", *options])

    def compile_units(name, units, base, prefix, out):
        # compile publishes into an existing parent.
        out.mkdir(parents=True, exist_ok=True)
        options, imports = [], []
        for unit in units:
            target = out / unit
            cli(
                "compile",
                "-c",
                base / f"{unit}.py",
                "--source-root",
                base,
                "--package-prefix",
                prefix,
                *imports,
                "-o",
                target,
            )
            options += [
                "--body",
                target / f"{unit}.acir",
                "--header",
                target / f"{unit}.interface.acir",
            ]
            imports += ["-I", target]
        return options, f"{prefix}.{units[-1]}"

    def link(options, top, out, *extra, expect=0):
        return run(
            [args.linker, *options, "--top", top, *extra, "--output", out],
            expect=expect,
        )

    def verify_design(directory, cwd=None, expect=0):
        return run(
            [args.linker, "--verify-only", "--design", directory],
            cwd=cwd,
            expect=expect,
        )

    def verify_package(path, cwd=None, expect=0):
        return run(
            [args.opt, path, "--gfir-verify", "-o", os.devnull], cwd=cwd, expect=expect
        )

    def refuses(result, expected):
        line = first_error(result.stderr)
        assert expected in line, f"{expected!r} is not in {line!r}"
        return line

    # The same units are linked in both modes. Both packages are read back
    # from disk; the hierarchy package also from a directory holding nothing
    # but its two files and from another working directory.
    designs, bundles = {}, {}
    for name, (root, units, flat, kept) in CASES.items():
        base = repo / "examples" / name
        work = scratch / name
        options, package = compile_units(
            name, units, base, f"example_{name}", work / "units"
        )
        link(options, f"{package}.{root}", work / "default")
        link(options, f"{package}.{root}", work / "hierarchy", "--preserve-hierarchy")
        default = (work / "default" / "design.gfir.mlir").read_text()
        design = (work / "hierarchy" / "design.gfir.mlir").read_text()
        designs[name] = design
        assert module_count(default) == flat, (name, module_count(default))
        assert module_count(design) == kept, (name, module_count(design))
        assert "gfir.hierarchy" not in default and "gfir.hierarchy = 1 : i64" in design
        verify_design(work / "default")
        verify_design(work / "hierarchy")
        verify_package(work / "default" / "design.gfir.mlir")
        run(
            [
                args.opt,
                work / "hierarchy" / "design.gfir.mlir",
                "--gfir-verify",
                "-o",
                work / "reprinted.mlir",
            ]
        )
        verify_package(work / "reprinted.mlir")
        assert (work / "reprinted.mlir").read_text() == design, "reprint differs"
        isolated = work / "isolated"
        isolated.mkdir()
        for kept_file in ("design.gfir.mlir", "gfir.json"):
            shutil.copyfile(work / "hierarchy" / kept_file, isolated / kept_file)
        elsewhere = Path(tempfile.mkdtemp(prefix="elsewhere-", dir=scratch))
        verify_design(isolated, cwd=elsewhere)
        verify_package(isolated / "design.gfir.mlir", cwd=elsewhere)
        # A referenced child can publish a Rule result into another Rule's
        # capture. Its availability must be known before that Rule executes.
        if name == "sibling_transitive":
            schedule = run(
                [
                    args.emitter,
                    isolated / "design.gfir.mlir",
                    "--input-stage",
                    "gfir",
                    "--target",
                    "cpp",
                    "--format",
                    "schedule",
                ],
                cwd=elsewhere,
            )
            assert "edge root.value.read -> root.observe result\n" in schedule.stdout
        emitted = run(
            [
                args.emitter,
                isolated / "design.gfir.mlir",
                "--input-stage",
                "gfir",
                "--target",
                "cpp",
            ],
            cwd=elsewhere,
        )
        check_bundle(emitted.stdout, root, kept)
        bundles[name] = emitted.stdout
        # HWIR continues to require the default link.
        lowered = run(
            [
                args.opt,
                work / "hierarchy" / "design.gfir.mlir",
                "--gfir-to-hwir",
                "-o",
                work / "hwir.mlir",
            ],
            expect="nonzero",
        )
        assert not (work / "hwir.mlir").exists(), "lowering wrote hardware"
        refuses(lowered, "link again without --preserve-hierarchy")
        print(
            f"CASE {name} default_modules={flat} hierarchy_modules={kept} "
            "cpp=split-files "
            f"sha256={hashlib.sha256(design.encode()).hexdigest()}"
        )

    # A design without references keeps its text: the flag is the difference.
    plain = designs["hello_counter"]
    flat = (scratch / "hello_counter" / "default" / "design.gfir.mlir").read_text()
    assert (
        plain.replace("gfir.hierarchy = 1 : i64, ", "") == flat
    ), "a design without references changed in the hierarchy link"
    print("CASE hello_counter text identical to the default link except the flag")

    # Edited copies of a package are verified as files, so no directory hash
    # comes first. Each edit breaks one binding fact; the first diagnostic
    # must name that fact.
    atomic = designs["sibling_atomic"]
    aliases = designs["sibling_aliases"]
    counter, ledger = symbol(atomic, "Counter"), symbol(atomic, "Ledger")
    writer, reader = symbol(atomic, "Writer"), symbol(atomic, "Reader")
    writer_actuals = (
        f"gfir.instance @Writer of @{writer} {{ref_actuals = ["
        '{formal = "counter", kind = "local_instance", symbol = @counter}, '
        '{formal = "ledger", kind = "local_instance", symbol = @ledger}]}'
    )
    reader_actuals = writer_actuals.replace(
        "@Writer of @" + writer, "@Reader of @" + reader
    )
    for row in (writer_actuals, reader_actuals):
        assert atomic.count(row) == 1, row
    system = symbol(atomic, "SiblingAtomic")
    header = f"gfir.module @{system}() -> () attributes "
    ports = 'domains = ["default"], input_names = [], output_names = [], '
    writer_actuals_text = writer_actuals.replace(
        "symbol = @counter}", "symbol = @Writer}"
    )
    # Writer and Reader accept the same two formals; the header keeps them apart.
    writer_formals = (
        f"@{writer}(%arg0: !ac.bits<1>) -> () attributes "
        '{domains = ["default"], input_names = ["allow"], output_names = [], '
        f'ref_formals = [{{name = "counter", target = @{counter}}}, '
        f'{{name = "ledger", target = @{ledger}}}]'
    )
    assert atomic.count(writer_formals) == 1, writer_formals
    # A cycle of reference bindings is refused by the path of its instances.
    # A source program cannot build one: an instance needs its actual first.
    alias_counter, relay, stepper = (
        symbol(aliases, name) for name in ("Counter", "Relay", "Stepper")
    )
    counter_header = (
        f"gfir.module @{alias_counter}() -> () attributes "
        '{domains = ["default"], input_names = [], output_names = [], '
    )
    shared = f"    gfir.instance @shared of @{alias_counter}\n"
    independent = f"    gfir.instance @independent of @{alias_counter}\n"
    for anchor in (counter_header, shared, independent):
        assert aliases.count(anchor) == 1, anchor

    def bound(instance, formal, target):
        assert instance.endswith("\n")
        return instance[:-1] + (
            f' {{ref_actuals = [{{formal = "{formal}", kind = "local_instance", symbol = @{target}}}]}}\n'
        )

    def forwarding_cycle(text):
        # Counter borrows a sibling that already borrows Counter.
        text = replace_once(
            text,
            counter_header,
            counter_header + f'ref_formals = [{{name = "relay", target = @{relay}}}], ',
        )
        text = replace_once(text, shared, bound(shared, "relay", "Relay"))
        return replace_once(text, independent, bound(independent, "relay", "Relay"))

    def accepting_cycle(text, extra=""):
        # Counter accepts itself, a new Rule of it calls through the formal,
        # and the two instances borrow each other.
        text = replace_once(
            text,
            counter_header,
            counter_header
            + f'ref_formals = [{{name = "peer", target = @{alias_counter}}}], ',
        )
        counter_end = f"    gfir.yield\n  }}\n  gfir.module @{stepper}()"
        exchange = (
            "    gfir.rule @exchange() -> () {\n"
            '      %0 = gfir.call ref(@peer)["increment"]() : () -> !ac.bits<8>\n'
            '      %1 = gfir.call ref(@peer)["read"]() : () -> !ac.bits<8>\n'
            "      gfir.yield\n"
            "    }\n"
        )
        text = replace_once(text, counter_end, exchange + extra + counter_end)
        text = replace_once(text, shared, bound(shared, "peer", "independent"))
        return replace_once(text, independent, bound(independent, "peer", "shared"))

    # Another Rule of the same definition writes the state the borrowed Method writes.
    bump = (
        "    gfir.rule @bump() -> () {\n"
        '      %0 = "ac.bits.constant"() <{value = #ac.math_int<1>}> : () -> !ac.bits<8>\n'
        "      gfir.write @count, %0 : !ac.bits<8>\n"
        "      gfir.yield\n"
        "    }\n"
    )

    # A new Method of Relay, which borrows a counter, or of the root, which
    # owns two. Its one call names a reference formal, an owned instance, or
    # an instance that does not exist.
    relay_tail = "    gfir.call @Stepper() : () -> ()\n    gfir.yield\n  }\n"
    root_tail = "      gfir.yield\n    }\n    gfir.yield\n  }\n  gfir.root"
    for anchor in (relay_tail, root_tail):
        assert aliases.count(anchor) == 1, anchor

    def method_call(owner_tail, call):
        head, tail = owner_tail.rsplit("    gfir.yield\n", 1)
        method = (
            "    gfir.method @peek() -> (!ac.bits<8>) {\n"
            f"      %1 = {call} : () -> !ac.bits<8>\n"
            "      gfir.yield %1 : !ac.bits<8>\n"
            "    }\n"
        )
        return replace_once(
            aliases, owner_tail, head + method + "    gfir.yield\n" + tail
        )

    edits = [
        (
            "no-flag",
            atomic.replace("gfir.hierarchy = 1 : i64, ", ""),
            "requires the gfir.hierarchy package flag",
        ),
        (
            "unknown-version",
            replace_once(
                atomic, "gfir.hierarchy = 1 : i64", "gfir.hierarchy = 2 : i64"
            ),
            "unsupported GFIR hierarchy version",
        ),
        (
            "missing-instance",
            replace_once(atomic, f"    gfir.instance @counter of @{counter}\n", ""),
            "reference actual must name an instance or formal",
        ),
        (
            "wrong-type",
            replace_once(
                atomic,
                reader_actuals,
                reader_actuals.replace("symbol = @counter}", "symbol = @ledger}"),
            ),
            "accepts the callee formal's definition",
        ),
        (
            "self-reference",
            replace_once(atomic, writer_actuals, writer_actuals_text),
            "an instance cannot be its own module reference",
        ),
        (
            "missing-actuals",
            replace_once(
                atomic,
                f"    {writer_actuals}\n",
                f"    gfir.instance @Writer of @{writer}\n",
            ),
            "reference actuals must cover exactly the callee's reference formals",
        ),
        (
            "unknown-formal",
            replace_once(
                atomic,
                'gfir.call ref(@ledger)["record"]',
                'gfir.call ref(@nope)["record"]',
            ),
            "module reference call must name a reference formal of this module",
        ),
        (
            "no-such-method",
            atomic.replace(
                'gfir.call ref(@counter)["increment"]',
                'gfir.call ref(@counter)["missing"]',
            ),
            "interface must resolve to a Method on the actual receiver",
        ),
        (
            "root-formals",
            replace_once(
                atomic,
                header + "{" + ports,
                header
                + "{"
                + ports
                + f'ref_formals = [{{name = "extra", target = @{counter}}}], ',
            ),
            "structured root has unbound module reference formals",
        ),
        (
            "duplicate-formal",
            replace_once(
                atomic,
                writer_formals,
                writer_formals.replace(
                    f'{{name = "ledger", target = @{ledger}}}',
                    f'{{name = "counter", target = @{ledger}}}',
                ),
            ),
            "reference formal names must differ from each other and from every port name",
        ),
        (
            "graph-reference-call",
            replace_once(
                atomic,
                'gfir.call ref(@counter)["increment"]() : () -> ()',
                "gfir.call ref(@counter)() : () -> ()",
            ),
            "a module reference call is an ordered Method call without a local receiver",
        ),
        (
            "missing-forward",
            replace_once(
                aliases,
                'kind = "forwarded_formal", symbol = @counter',
                'kind = "forwarded_formal", symbol = @nope',
            ),
            "reference actual must name an instance or formal",
        ),
        (
            "reference-cycle",
            forwarding_cycle(aliases),
            "reference bindings form a cycle: root.shared -> root.Relay -> root.shared",
        ),
        (
            "accepting-cycle",
            accepting_cycle(aliases),
            "reference bindings form a cycle: root.shared -> root.independent -> root.shared",
        ),
        (
            "accepting-writer",
            accepting_cycle(aliases, bump),
            "child Method state overlaps a local Rule writer",
        ),
        (
            "method-unknown-formal",
            method_call(relay_tail, 'gfir.call ref(@gone)["read"]()'),
            "module reference call must name a reference formal of this module",
        ),
        (
            "method-unknown-interface",
            method_call(root_tail, 'gfir.call @independent["missing"]()'),
            "interface must resolve to a Method on the actual receiver",
        ),
        (
            "method-unknown-receiver",
            method_call(root_tail, 'gfir.call @nosuch["read"]()'),
            "call receiver must name an instance of this module",
        ),
    ]
    negatives = scratch / "negatives"
    negatives.mkdir()
    for label, text, expected in edits:
        target = negatives / f"{label}.mlir"
        target.write_text(text)
        line = refuses(verify_package(target, expect="nonzero"), expected)
        print(f"NEG {label}: {line}")

    # Two of the edits reach the other entry points that read a package. A
    # directory is given a matching gfir.json so that its hash check passes
    # and the binding check is what refuses.
    for label, case, expected in (
        (
            "no-such-method",
            "sibling_atomic",
            "interface must resolve to a Method on the actual receiver",
        ),
        (
            "method-unknown-interface",
            "sibling_aliases",
            "interface must resolve to a Method on the actual receiver",
        ),
    ):
        broken = negatives / f"{label}.mlir"
        directory = negatives / f"{label}-directory"
        directory.mkdir()
        shutil.copyfile(broken, directory / "design.gfir.mlir")
        manifest = json.loads((scratch / case / "hierarchy" / "gfir.json").read_text())
        manifest["design"]["sha256"] = hashlib.sha256(broken.read_bytes()).hexdigest()
        (directory / "gfir.json").write_text(json.dumps(manifest) + "\n")
        print(
            f"NEG {label} verify-only: "
            + refuses(verify_design(directory, expect="nonzero"), expected)
        )
        emitted = run(
            [args.emitter, broken, "--input-stage", "gfir", "--target", "cpp"],
            expect="nonzero",
        )
        assert not emitted.stdout, "the emitter wrote a bundle for a broken package"
        print(f"NEG {label} emit: " + refuses(emitted, expected))

    # An absent list and an explicit empty one bind the same nothing. Another
    # tool spells empty lists out; the three entry points read every spelling
    # alike, the reprint keeps the spelling, and the emitted bundle is identical.
    plain_header = counter_header + "source_owner"
    assert aliases.count(plain_header) == 1, plain_header
    empty_header = counter_header + "ref_formals = [], source_owner"
    no_actuals = " {ref_actuals = []}\n"
    accepted = scratch / "accepted"
    accepted.mkdir()
    spellings = (
        ("empty-formals", replace_once(aliases, plain_header, empty_header)),
        (
            "empty-actuals",
            aliases.replace(shared, shared[:-1] + no_actuals).replace(
                independent, independent[:-1] + no_actuals
            ),
        ),
    )
    assert spellings[1][1].count(no_actuals.strip()) == 2
    spellings += (
        ("empty-both", replace_once(spellings[1][1], plain_header, empty_header)),
    )
    elsewhere = Path(tempfile.mkdtemp(prefix="elsewhere-", dir=scratch))
    for label, text in spellings:
        assert text != aliases, label
        target = accepted / f"{label}.mlir"
        target.write_text(text)
        verify_package(target)
        reprint = accepted / f"{label}.reprint.mlir"
        run([args.opt, target, "--gfir-verify", "-o", reprint])
        assert (
            reprint.read_text() == text
        ), f"{label}: the reprint dropped an empty list"
        verify_package(reprint)
        directory = accepted / f"{label}-directory"
        directory.mkdir()
        shutil.copyfile(target, directory / "design.gfir.mlir")
        manifest = json.loads(
            (scratch / "sibling_aliases" / "hierarchy" / "gfir.json").read_text()
        )
        manifest["design"]["sha256"] = hashlib.sha256(text.encode()).hexdigest()
        (directory / "gfir.json").write_text(json.dumps(manifest) + "\n")
        verify_design(directory, cwd=elsewhere)
        emitted = run(
            [args.emitter, target, "--input-stage", "gfir", "--target", "cpp"]
        )
        assert (
            emitted.stdout == bundles["sibling_aliases"]
        ), f"{label}: C++ bundle differs"
        print(
            f"ACCEPT {label}: read as a file, as a reprint and as a directory; "
            "identical C++ bundle"
        )

    # Source programs include two positive cases of nested Method calls.
    sources = scratch / "sources"
    sources.mkdir()
    programs = {
        # label: (text, stage, diagnostic or receiver, enclosing Method)
        "runtime-select": (
            RUNTIME_SELECT,
            "hierarchy",
            "a module reference must stay a static formal or instance",
            None,
        ),
        "writer-conflict": (
            WRITER_CONFLICT,
            "hierarchy",
            "conflicting writes to",
            None,
        ),
        "root-formals": (
            ROOT_FORMALS,
            "both",
            "structured root has unbound instance parameters",
            None,
        ),
        "integer-target": (
            INTEGER_TARGET,
            "both",
            "structured v1 does not admit integer module parameters",
            None,
        ),
        "stored-reference": (
            STORED_REFERENCE,
            "front-end",
            "ports require bool or Annotated[int, range(1 << WIDTH)]",
            None,
        ),
        "rebound-reference": (
            REBOUND_REFERENCE,
            "front-end",
            "Rule local cannot rebind a captured input",
            None,
        ),
        "method-borrowed": (METHOD_BORROWED, "nested", "ref(@other)", "peek"),
        "method-owned": (METHOD_OWNED, "nested", "@child", "inspect"),
    }
    for label, (text, stage, expected, inside) in programs.items():
        base = sources / label
        base.mkdir()
        # Package and unit names are Python identifiers.
        unit = label.replace("-", "_")
        (base / f"{unit}.py").write_text(text)
        compiled = run(
            [
                sys.executable,
                "-m",
                "pycircuit.cli",
                "compile",
                "-c",
                base / f"{unit}.py",
                "--source-root",
                base,
                "--package-prefix",
                f"negative_{unit}",
                "-o",
                base / "unit",
            ],
            expect="nonzero" if stage == "front-end" else 0,
        )
        if stage == "front-end":
            line = refuses(compiled, expected)
            print(f"SOURCE {label}: refused by the front-end: {line}")
            continue
        options = [
            "--body",
            base / "unit" / f"{unit}.acir",
            "--header",
            base / "unit" / f"{unit}.interface.acir",
        ]
        top = f"negative_{unit}.{unit}.Bench"
        # Only the hierarchy link is under test. The default link is run for
        # the record and asserted where both modes are known to agree.
        plain = link(
            options,
            top,
            base / "default",
            expect="nonzero" if stage == "both" else None,
        )
        kept = link(
            options,
            top,
            base / "hierarchy",
            "--preserve-hierarchy",
            expect=0 if stage == "nested" else "nonzero",
        )
        published = "published" if (base / "default").exists() else "published nothing"
        if stage == "nested":
            assert (
                plain.returncode == 0 and published == "published"
            ), f"{label}: default link exit {plain.returncode} {published}"
            verify_design(base / "hierarchy")
            target = base / "hierarchy" / "design.gfir.mlir"
            reprint = base / "reprinted.mlir"
            run([args.opt, target, "--gfir-verify", "-o", reprint])
            assert reprint.read_bytes() == target.read_bytes(), label
            verify_package(reprint)
            check_nested_call(reprint.read_text(), inside, expected)
            emitted = run(
                [args.emitter, reprint, "--input-stage", "gfir", "--target", "cpp"]
            )
            check_bundle(emitted.stdout, "Bench", 3)
            print(
                f"SOURCE {label}: preserved {inside} -> {expected}.read, "
                "C++ emitted nested call"
            )
        else:
            assert not (
                base / "hierarchy"
            ).exists(), f"{label}: the hierarchy link published a directory"
            line = refuses(kept, expected)
            if stage == "both":
                refuses(plain, expected)
                assert (
                    published == "published nothing"
                ), f"{label}: default link published"
            print(
                f"SOURCE {label}: hierarchy link refused and published nothing: {line}"
            )
        # Reported, not asserted: the default link closes what the hierarchy
        # link keeps, and may also exit nonzero without a diagnostic.
        print(
            f"SOURCE {label}: default link exit {plain.returncode} {published} "
            f"diagnostic={first_error(plain.stderr) or '<none>'}"
        )

    # The option produces a representation; it neither verifies nor lowers one.
    units = scratch / "sibling_atomic" / "units"
    options = []
    for unit in ("sibling_atomic", "bench"):
        options += [
            "--body",
            units / unit / f"{unit}.acir",
            "--header",
            units / unit / f"{unit}.interface.acir",
        ]
    top = "example_sibling_atomic.bench.SiblingAtomic"
    conflicts = run(
        [
            args.linker,
            *options,
            "--top",
            top,
            "--preserve-hierarchy",
            "--verify-only",
            "--design",
            scratch / "sibling_atomic" / "hierarchy",
        ],
        expect=2,
    )
    assert "cannot be combined" in conflicts.stderr, conflicts.stderr
    conflicts = run(
        [
            args.linker,
            *options,
            "--top",
            top,
            "--preserve-hierarchy",
            "--target",
            "final",
            "--output",
            scratch / "final.ac",
        ],
        expect=2,
    )
    assert "cannot be combined" in conflicts.stderr, conflicts.stderr
    assert not (scratch / "final.ac").exists()
    print("OPTION --preserve-hierarchy refuses --verify-only and --target final")


if __name__ == "__main__":
    main()
