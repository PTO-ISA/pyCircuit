"""Expand only the regular 3x3 wiring and installed calendar into mesh.py."""

from pathlib import Path

DIRECTIONS = ("north", "east", "south", "west")


def neighbors(node):
    row, col = divmod(node, 3)
    return dict(
        zip(
            DIRECTIONS,
            (
                node - 3 if row else None,
                node + 1 if col < 2 else None,
                node + 3 if row < 2 else None,
                node - 1 if col else None,
            ),
            strict=True,
        )
    )


def render():
    edges = [
        (a, b)
        for a in range(9)
        for b in sorted(n for n in neighbors(a).values() if n is not None)
    ]
    direction = {
        (a, b): d for a in range(9) for d, b in neighbors(a).items() if b is not None
    }
    # source, first relative tick, fixed ingress slot. Each window has capacity4.
    calendar = [
        (0, 10, 0x21),
        (0, 14, 0x30),
        (0, 16, 0x30),
        (7, 28, 0x28),
        (0, 17, 0x22),
        (7, 28, 0x28),
        (7, 26, 0x24),
        (7, 24, 0x21),
        (7, 26, 0x30),
    ]
    lines = ["\n\n# BEGIN GENERATED MESH WIRING\n@ac.module\ndef Mesh(\n"]
    lines.extend(f"    task{n}: TaskRequest,\n" for n in range(9))
    lines.append(
        "    read_index: ac.u5,\n) -> tuple[DomainStatus, NetworkStatus, "
        + ", ".join(["NodeStatus"] * 9)
        + "]:\n"
    )
    for i, (a, b) in enumerate(edges):
        lines.append(
            f"""    link_{a}_{b} = ac.queue[Flit](
        depth=4, latency={3 if (a,b)==(1,4) else 2}, ready_policy="local_occupancy",
        in_valid=sent[{i}:{i+1}], in_data=r{a}_packet, out_ready=popped[{i}:{i+1}],
    )
"""
        )
    lines.append("    network_empty = NetworkOccupancy(sent, popped)\n")
    reports = ", ".join(f"n{n}_plan.report" for n in reversed(range(9)))
    completed = ", ".join(f"n{n}_status.done" for n in reversed(range(9)))
    lines.append(
        f"    domain, history = AlignDomain(ac.concat({reports}), ac.concat({completed}), network_empty, faults)\n"
    )
    for n in range(9):
        lines.append(
            f"    expected{n} = ExpectedBytes(n0_plan, n7_plan, 0x{1<<(2*n):05X}, {n})\n"
        )
        lines.append(
            f"""    n{n}_tx, n{n}_status, n{n}_plan, n{n}_fault = Node(
        task{n}, domain, {n}, {1<<n}, injected[{n}:{n+1}], r{n}_delivery,
        landed[{n}:{n+1}], faults, expected{n}, read_index,
    )
"""
        )
    result_fields = (
        ["packet", "delivery", "fault", "inject"]
        + [f"push_{d}" for d in DIRECTIONS]
        + [f"pop_{d}" for d in DIRECTIONS]
    )
    for n in range(9):
        source, start, slot = calendar[n]
        lines.append(
            f"    slot{n} = CalReg(domain, n{source}_plan.count, {start}, 0x{slot:02X})\n"
        )
        lines.append(
            "    (" + ", ".join(f"r{n}_{f}" for f in result_fields) + ") = Router(\n"
        )
        lines.append(f"        slot{n}, 0x{1<<(2*n+1):05X}, 0x{1<<(2*n):05X},\n")
        peers = neighbors(n)
        lines.append(
            "        "
            + ", ".join(
                f"0x{0 if p is None else 1<<(2*p+1):05X}" for p in peers.values()
            )
            + ",\n"
        )
        lines.append(f"        n{n}_tx,\n")
        for p in peers.values():
            lines.append(
                "        "
                + (
                    "Ingress()"
                    if p is None
                    else f"Ingress(valid=link_{p}_{n}.valid, flit=link_{p}_{n}.data)"
                )
                + ",\n"
            )
        lines.append(
            "        "
            + ", ".join(
                "0" if p is None else f"link_{n}_{p}.ready" for p in peers.values()
            )
            + ",\n    )\n"
        )
    for name, values in [
        ("raw_faults", [f"r{n}_fault | n{n}_fault" for n in reversed(range(9))]),
        ("raw_sent", [f"r{a}_push_{direction[a,b]}" for a, b in reversed(edges)]),
        ("raw_popped", [f"r{b}_pop_{direction[b,a]}" for a, b in reversed(edges)]),
        ("raw_landed", [f"r{n}_delivery.valid" for n in reversed(range(9))]),
        ("raw_injected", [f"r{n}_inject" for n in reversed(range(9))]),
        ("readable", [f"link_{a}_{b}.valid" for a, b in reversed(edges)]),
    ]:
        lines.append(
            f"    {name} = ac.concat(\n"
            + "".join(f"        {v},\n" for v in values)
            + "    )\n"
        )
    lines.append(
        """    sent, popped, landed, injected, faults = ResolveReservations(
        history, raw_faults, raw_sent, raw_popped, raw_landed, raw_injected,
    )
    network = NetworkStatus(sent=sent, readable=readable, delivered=landed,
                            injected=injected, faults=faults, empty=network_empty)
"""
    )
    lines.append(
        "    return domain, network, "
        + ", ".join(f"n{n}_status" for n in range(9))
        + "\n"
    )
    return "".join(lines)


if __name__ == "__main__":
    path = Path(__file__).with_name("mesh.py")
    original = path.read_text().split("\n\n# BEGIN GENERATED MESH WIRING")[0]
    path.write_text(original + render())
