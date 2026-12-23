"""Generate ROM images and observations for autonomous PTO copy replay."""

import ast


CYCLES = 80


# ndf: implements=WSE-SPEC-005
def render(template: str, writes: list[dict]) -> tuple[str, str]:
    """Lower the two ROMs and generate passive System observations."""
    if not writes:
        raise ValueError("the System needs at least one write")
    producer, consumer, ends = [], [], []
    counts = [0] * 4
    for item in writes:
        address, words = item["dst"], item["words"]
        counter, spr = item["counter"], item["spr"]
        payload = sum(word << (32 * j) for j, word in enumerate(words))
        producer.extend(
            [
                f"Instruction(op=MOV, reg=0, imm={payload:#x})",
                f"Instruction(op=WRITE_NOTIFY, reg=0, addr={address}, "
                f"length={4 * len(words)}, counter={counter})",
            ]
        )
        counts[counter] += 1
        consumer.extend(
            [
                f"Instruction(op=MOV, reg=0, imm={counts[counter]})",
                f"Instruction(op=SUBSCRIBE, reg=0, counter={counter}, spr={spr})",
                f"Instruction(op=WAIT, spr={spr})",
            ]
        )
        consumer.extend(
            f"Instruction(op=LOAD, reg={j + 1}, addr={address + 4 * j})"
            for j in range(len(words))
        )
        ends.append(len(consumer))
    if max(len(producer), len(consumer)) > 31:
        raise ValueError("the five-bit PC needs a HALT address after each program")
    kernel = _kernel(template, {"producer": producer, "consumer": consumer})
    bench = _bench(writes, len(producer), ends, counts)
    return kernel, bench


def _kernel(template, programs):
    """Keep the instruction format, function signatures and fetch in the original source."""
    lines = template.splitlines(keepends=True)
    # Replace bodies from bottom to top so the original source spans stay valid.
    for node in reversed(ast.parse(template).body):
        if not isinstance(node, ast.FunctionDef) or node.name not in programs:
            continue
        match = node.body[0]
        if not isinstance(match, ast.Match) or ast.unparse(match.subject) != "pc":
            raise ValueError(f"expected a pc-indexed ROM in {node.name}")
        replacement = ["    match pc:"]
        for pc, instruction in enumerate(programs.pop(node.name)):
            replacement.extend(
                [f"        case {pc}:", f"            inst = {instruction}"]
            )
        replacement.extend(
            [
                "        case _:",
                "            inst = Instruction(op=HALT)",
                "",
            ]
        )
        lines[match.lineno - 1 : match.end_lineno] = ["\n".join(replacement)]
    if programs:
        raise ValueError("missing producer or consumer ROM")
    return "".join(lines)


def _bench(writes, producer_end, ends, counts):
    """Observe register readback from two nodes running the generated ROMs."""
    source = [
        '"""Observe PTO copy data after autonomous peer writes and local loads."""',
        "",
        "# ruff: noqa: F823, N802 -- captured state and System name.",
        "import pycircuit as ac",
        "from wse.node import Link, Node",
        "",
        "",
        "@ac.system",
        "def Replay():",
        "    forward = Link()",
        "    reverse = Link()",
        "    pa, ra, ca = Node(0, forward, reverse)",
        "    pb, rb, cb = Node(1, reverse, forward)",
        "    cycle: ac.u7 = 0",
        "",
        "    @ac.rule",
        "    def observe() -> None:",
    ]
    for index, item in enumerate(writes):
        final = index + 1 == len(writes)
        condition = f"cycle == {CYCLES - 1}" if final else f"pb == {ends[index]}"
        source.append(f"        if {condition}:")
        if final:
            source.extend(
                [
                    f'            assert pa == {producer_end}, "producer stuck"',
                    f'            assert pb == {ends[-1]}, "consumer stuck"',
                ]
            )
            for counter, count in enumerate(counts):
                source.extend(
                    [
                        f'            assert ca[{counter}] == 0, "source notified itself"',
                        f'            assert cb[{counter}] == {count}, "completion count"',
                    ]
                )
        for j in range(len(item["words"])):
            source.extend(
                [
                    f"            address_{index}_{j}: ac.u19 = {item['dst'] + 4 * j}",
                    f"            value_{index}_{j}: ac.u32 = rb[{j + 1}][0:32]",
                    '            ac.log("info", "PTO word", '
                    f"address_{index}_{j}, value_{index}_{j})",
                ]
            )
        if final:
            source.append(
                '            ac.log("info", "PTO complete", cb[0], cb[1], cb[2], cb[3])'
            )
    source.extend(["        cycle = cycle + 1", ""])
    return "\n".join(source)
