"""Read back construction graphs and count call sites independently of lanes."""

import argparse
import os
import re
import subprocess
import sys
from collections import Counter
from pathlib import Path

parser = argparse.ArgumentParser()
for option in ("repo", "source-compiler", "linker", "scratch"):
    parser.add_argument("--" + option, required=True)
args = parser.parse_args()
scratch = Path(args.scratch).resolve()
env = dict(
    os.environ,
    PYTHONPATH=str(Path(args.repo).resolve() / "python"),
    PYTHONDONTWRITEBYTECODE="1",
    PYCIRCUIT_SOURCE_COMPILER=args.source_compiler,
    PYCIRCUIT_LINKER=args.linker,
)


def compile_unit(name, source, error=None):
    folder = scratch / name
    folder.mkdir(parents=True)
    (folder / "bank.py").write_text(source)
    proc = subprocess.run(
        [
            sys.executable,
            "-m",
            "pycircuit.cli",
            "compile",
            "-c",
            "bank.py",
            "--source-root",
            folder,
            "-o",
            "unit",
        ],
        env=env,
        cwd=folder,
        capture_output=True,
        text=True,
        timeout=120,
    )
    diagnostics = proc.stdout + proc.stderr
    assert proc.returncode == (1 if error else 0), diagnostics
    if error:
        assert error in diagnostics and "Traceback" not in diagnostics, diagnostics
    return folder


def link(folder, output, *options, error=None):
    result = subprocess.run(
        [
            args.linker,
            "--body",
            "unit/bank.acir",
            "--header",
            "unit/bank.interface.acir",
            "--top",
            "bank.Top",
            *options,
            "--output",
            output,
        ],
        env=env,
        cwd=folder,
        capture_output=True,
        text=True,
        timeout=120,
    )
    if error:
        assert result.returncode == 1 and error in result.stderr, result.stderr
        return
    assert result.returncode == 0, result.stderr
    subprocess.run(
        [args.linker, "--verify-only", "--design", output],
        env=env,
        cwd=folder,
        check=True,
    )
    return (folder / output / "design.gfir.mlir").read_text()


def operations(text, mnemonic):
    # Restrict matches to operations, excluding names in source-location tables.
    return re.findall(
        rf'^\s*(?:%[^\n=]+=\s*)?"?{re.escape(mnemonic)}"?(?=[\s(]).*$',
        text,
        re.MULTILINE,
    )


def check_bank(folder, ir, loops, children, queues=0):
    acir = (folder / "unit/bank.acir").read_text()
    for text, dialect in ((acir, "ac.source"), (ir, "gfir")):
        assert len(operations(text, dialect + ".static_for")) == loops, folder
        assert operations(text, dialect + ".static_bind"), folder
        assert operations(text, "ac.static.get"), folder
        if queues:
            assert len(operations(text, dialect + ".static_if")) == 1, folder
        calls = operations(text, dialect + ".instance")
        for child, count in Counter(children).items():
            matches = [c for c in calls if re.search(rf" of @bank\.{child}\b", c)]
            assert len(matches) == count, (folder, child, matches)
        # ACIR has a dedicated queue op. GFIR calls a native FIFO primitive.
        if dialect == "ac.source":
            assert len(calls) == len(children), calls
            assert len(operations(text, "ac.source.queue")) == queues, folder
        else:
            assert len(calls) == len(children) + queues, calls


for n in (2, 40):
    source = f"""import pycircuit as ac

@ac.module
def Accumulator(delta: ac.u8) -> ac.u8:
    total: ac.u8 = 0

    @ac.rule
    def update() -> None:
        total = total + delta

    return total

@ac.module
def Split(value: ac.u8) -> tuple[ac.u8, ac.u8]:
    return value + 1, value

@ac.module
def Top(requests: ac.table[{n}, ac.u8]) -> tuple[ac.u8, ac.u8, ac.u8, ac.u8, ac.u8]:
    data = ac.array[ac.u8]({n})
    echo = ac.array[ac.u8]({n})
    saved = ac.array[ac.u8]({n})
    for i in range({n}):
        saved[i] = Accumulator(data[i])
        data[i], echo[i] = Split(requests[i])
    return saved[0], saved[{n - 1}], echo[0], echo[{n - 1}], saved[{n // 2}]
"""
    work = compile_unit(str(n), source)
    ir = link(work, "linked", "--preserve-hierarchy")
    check_bank(work, ir, 1, ("Accumulator", "Split"))
    default_ir = link(work, "default")
    check_bank(work, default_ir, 1, ("Accumulator", "Split"))


chain = compile_unit(
    "chain",
    """import pycircuit as ac
N = 3

@ac.module
def Add(value: ac.u8) -> ac.u8:
    return value + 1

@ac.module
def Top(value: ac.u8) -> ac.u8:
    data = ac.array[ac.u8](N)
    data[N - 1] = Add(value)
    for i in range(N - 1):
        data[i] = Add(data[i + 1])
    for j in range(0):
        unused = Add(value)
    return data[0]
""",
)
graph = link(chain, "linked", "--preserve-hierarchy")
# The empty loop cannot instantiate an additional Add.
check_bank(chain, graph, 2, ("Add", "Add"))


grid = compile_unit(
    "grid",
    """import pycircuit as ac

@ac.module
def Add(value: ac.u8) -> ac.u8:
    return value + 1

@ac.module
def Top(value: ac.u8) -> tuple[
    ac.u8, ac.u8, ac.u8, ac.u8, ac.u8, ac.u8,
    ac.u1, ac.u1, ac.u1, ac.u1, ac.u8, ac.u8, ac.u8, ac.u8
]:
    data = ac.array[ac.u8](6)
    ready = ac.array[ac.u1](4)
    valid = ac.array[ac.u1](4)
    edges = ac.array[ac.u8](4)
    link_id = 0
    for row in range(2):
        for col in range(3):
            lane = row * 3 + col
            if lane % 3 < 2:
                data[lane] = Add(data[lane + 1])
                ready[link_id], valid[link_id], edges[link_id] = ac.queue[ac.u8](
                    value[link_id:link_id + 1], data[lane], value[0:1], depth=2
                )
                link_id = link_id + 1
            else:
                data[lane] = Add(value)
    return (
        data[0], data[1], data[2], data[3], data[4], data[5],
        valid[0], valid[1], valid[2], valid[3],
        edges[0], edges[1], edges[2], edges[link_id - 1],
    )
""",
)
grid_ir = link(grid, "linked", "--preserve-hierarchy")
check_bank(grid, grid_ir, 2, ("Add", "Add"), queues=1)


# Two adjacent clients may borrow the same cell. With a shared choice
# exactly one of them can update it. Per-client choices do not exclude this.
references = """import pycircuit as ac

@ac.module
def Cell(delta: ac.u8):
    total: ac.u8 = 0

    @ac.method
    def add() -> ac.u8:
        total = total + delta
        return total

@ac.module
def Client(left: Cell, right: Cell, choose: ac.u1) -> ac.u8:
    @ac.rule
    def update() -> ac.u8:
        if choose:
            value = right.add()
        else:
            value = left.add()
        return value

    return update

@ac.module
def Top(deltas: ac.table[3, ac.u8], choose: ac.u1) -> tuple[ac.u8, ac.u8]:
    cells = ac.array[Cell](3)
    totals = ac.array[ac.u8](2)
    for i in range(3):
        cells[i] = Cell(deltas[i])
    for j in range(2):
        totals[j] = Client(cells[j], cells[j + 1], choose)
    return totals[0], totals[1]
"""
work = compile_unit("references", references)
ir = link(work, "linked", "--preserve-hierarchy")
check_bank(work, ir, 2, ("Cell", "Client"))
conflict = compile_unit(
    "overlap",
    references.replace("choose: ac.u1) -> tuple", "choose: ac.u2) -> tuple").replace(
        "cells[j + 1], choose)", "cells[j + 1], choose[j:j + 1])"
    ),
)
link(conflict, "linked", "--preserve-hierarchy", error="conflicting writes")


# Two credits connect the same pair of Rule templates. The second lane must
# run first, and a stalled sink must suppress both transfers when full.
credit_chain = compile_unit(
    "credits",
    """import pycircuit as ac

@ac.module
def Channel():
    data = ac.queue[ac.u8](depth=1, latency=1, ready_policy="downstream_pop")
    tags = ac.queue[ac.u8](depth=1, latency=1, ready_policy="downstream_pop")

    @ac.method
    def send(value: ac.u8) -> None:
        data.push(value)
        tags.push(value + 1)

    @ac.method
    def receive() -> ac.u8:
        value = data.pop()
        tag = tags.pop()
        assert tag == value + 1, "channel tag"
        return value

@ac.module
def Source(outgoing: Channel, value: ac.u8) -> ac.u8:
    @ac.rule
    def produce() -> ac.u8:
        outgoing.send(value)
        return value
    return produce

@ac.module
def Stage(incoming: Channel, outgoing: Channel) -> ac.u8:
    @ac.rule
    def transfer() -> ac.u8:
        value = incoming.receive()
        outgoing.send(value)
        return value
    return transfer

@ac.module
def Sink(incoming: Channel, take: ac.u1) -> ac.u8:
    @ac.rule(guard=lambda: take)
    def consume() -> ac.u8:
        return incoming.receive()
    return consume

@ac.module
def Top(value: ac.u8, take: ac.u1) -> tuple[ac.u8, ac.u8, ac.u8, ac.u8]:
    channels = ac.array[Channel](3)
    moved = ac.array[ac.u8](2)
    for i in range(3):
        channels[i] = Channel()
    sent = Source(channels[0], value)
    for j in range(2):
        moved[j] = Stage(channels[j], channels[j + 1])
    received = Sink(channels[2], take)
    return sent, moved[0], moved[1], received
""",
)
link(credit_chain, "linked", "--preserve-hierarchy")


# The neighbor's pop and the local pop both feed the same producer Rule.
# Dropping the local edge would hide the cycle between the two local queues.
mixed = compile_unit(
    "mixed",
    """import pycircuit as ac

@ac.module
def Channel():
    data = ac.queue[ac.u8](depth=1, latency=1, ready_policy="downstream_pop")

    @ac.method
    def send(value: ac.u8) -> None:
        data.push(value)

    @ac.method
    def receive() -> ac.u8:
        return data.pop()

@ac.module
def Client(left: Channel, right: Channel) -> ac.u8:
    first = ac.queue[ac.u8](depth=1, latency=1, ready_policy="downstream_pop")
    second = ac.queue[ac.u8](depth=1, latency=1, ready_policy="downstream_pop")

    @ac.rule
    def produce() -> None:
        value = second.pop()
        first.push(value)
        left.send(value)

    @ac.rule
    def consume() -> ac.u8:
        value = first.pop() + right.receive()
        second.push(value)
        return value
    return consume

@ac.module
def Top() -> ac.u8:
    channels = ac.array[Channel](3)
    moved = ac.array[ac.u8](2)
    for i in range(3):
        channels[i] = Channel()
    for j in range(2):
        moved[j] = Client(channels[j], channels[j + 1])
    return moved[0]
""",
)
link(mixed, "linked", "--preserve-hierarchy", error="dependency cycle")


# Reading one field must not implicitly demand the entire record. The
# sibling is gated independently for every child in the bank.
fields = compile_unit(
    "fields",
    """import pycircuit as ac

@ac.struct
class Status:
    available: ac.u1
    data: ac.u8

@ac.module
def Child(enabled: ac.u1, value: ac.u8) -> Status:
    @ac.rule(guard=lambda: enabled)
    def sample() -> ac.u8:
        return value

    return Status(available=enabled, data=sample)

@ac.module
def Top(enable: ac.u2, value: ac.u8) -> tuple[ac.u1, ac.u1, ac.u8, ac.u8]:
    statuses = ac.array[Status](2)
    for i in range(2):
        statuses[i] = Child(enable[i:i+1], value)
    return statuses[0].available, statuses[1].available, statuses[0].data, statuses[1].data
""",
)
check_bank(fields, link(fields, "linked", "--preserve-hierarchy"), 1, ("Child",))


# First is constructed before Second, but its Rule cannot run until
# Second has supplied the corresponding value. Site IDs follow construction.
observations = compile_unit(
    "observations",
    """import pycircuit as ac

@ac.module
def Record(value: ac.u8) -> ac.u8:
    @ac.rule
    def capture() -> ac.u8:
        ac.log("info", "saved", value)
        return value

    return capture

@ac.module
def First(value: ac.u8) -> tuple[ac.u8, ac.u8]:
    @ac.rule
    def consume() -> ac.u8:
        result = value + 20
        ac.log("info", "first", result)
        return result

    return consume, value

@ac.module
def Second(value: ac.u8) -> tuple[ac.u8, ac.u8]:
    @ac.rule
    def produce() -> ac.u8:
        result = value + 10
        ac.log("info", "second", result)
        return result

    return produce, value

@ac.module
def Top(requests: ac.table[2, ac.u8]) -> tuple[ac.u8, ac.u8, ac.u8, ac.u8]:
    saved = ac.array[ac.u8](2)
    left = ac.array[ac.u8](2)
    right = ac.array[ac.u8](2)
    echo_left = ac.array[ac.u8](2)
    echo_right = ac.array[ac.u8](2)
    for i in range(2):
        saved[i] = Record(requests[i])
    for j in range(2):
        left[j], echo_left[j] = First(right[j])
        right[j], echo_right[j] = Second(saved[j])
    return left[0], left[1], echo_left[1], echo_right[0]
""",
)
check_bank(
    observations,
    link(observations, "linked", "--preserve-hierarchy"),
    2,
    ("Record", "First", "Second"),
)


def invalid(name, body, reason):
    source = """import pycircuit as ac

@ac.module
def Top(value: ac.u8) -> ac.u8:
    data = ac.array[ac.u8](2)
    data[0] = value
"""
    compile_unit(name, source + body, reason)


invalid(
    "duplicate", "    data[0] = value\n    return data[0]\n", "duplicate ac.array binding"
)
invalid("bounds", "    return data[2]\n", "ac.array index out of range")
invalid("missing", "    return data[1]\n", "undriven ac.array element")
invalid("index", "    return data[value]\n", "requires a closed Integer")
invalid(
    "rebound",
    "    slot = 1\n    slot = value\n    return data[slot]\n",
    "requires a closed Integer",
)
invalid(
    "shadow",
    "    for value in range(1):\n        data[value + 1] = value\n    return data[1]\n",
    "shadows an existing binding",
)
invalid(
    "dynamic-branch",
    "    for i in range(1):\n        if value == 0:\n            data[i + 1] = value\n"
    "    return data[0]\n",
    "requires a closed Integer",
)
invalid(
    "partial",
    "    data[0][0:1] = value[0:1]\n    return data[0]\n",
    "bind a whole ac.array element",
)
invalid(
    "type",
    "    other = ac.array[ac.u1](1)\n    other[0] = value\n    return value\n",
    "changes the hardware type",
)

# A varying value is legal as data or an offset, never as the configuration
# of one shared hardware template. In particular, do not take max(depth).
compile_unit(
    "varying-depth",
    """import pycircuit as ac

@ac.module
def Top(value: ac.u8) -> ac.u8:
    ready = ac.array[ac.u1](2)
    valid = ac.array[ac.u1](2)
    data = ac.array[ac.u8](2)
    for i in range(2):
        ready[i], valid[i], data[i] = ac.queue[ac.u8](
            value[0:1], value, value[1:2], depth=i + 2
        )
    return data[0]
""",
    "requires a uniform hardware parameter",
)
