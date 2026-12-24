"""Check Link timing and BSP broadcasts independently of the Mesh."""

# ruff: noqa: F823, N802 -- captured state and System name.
import pycircuit as ac
from wse.model.bsp import BspRequest, BspSync, combine
from wse.model.router import Link, Tile


# ndf: verifies=WSE-VER-004
@ac.system
def Exercise():
    tick: ac.u8 = 0
    # Exercise one Link every cycle, independently of Router input rotation.
    link = Link()
    sent: ac.u3 = 0
    received: ac.u3 = 0

    # Slots 0 and 7 can start together. Their members 0 and 2 then meet
    # in slot 3. Each request stays high through its own start cycle.
    n0 = BspRequest(groups=9, ready=1 if tick < 6 else (8 if tick < 10 else 0))
    n1 = BspRequest(groups=1, ready=1 if (tick >= 2) & (tick < 6) else 0)
    n2 = BspRequest(
        groups=136, ready=128 if tick < 6 else (8 if (tick >= 8) & (tick < 10) else 0)
    )
    n8 = BspRequest(groups=128, ready=128 if (tick >= 4) & (tick < 6) else 0)
    start = BspSync(combine(combine(n0, n1), combine(n2, n8)))

    @ac.rule
    def check_bsp() -> None:
        # Consecutive barriers on slot 0 must not reuse a single release.
        expected: ac.u8 = (
            1 if tick == 3 else 129 if tick == 5 else 8 if tick == 9 else 0
        )
        assert start == expected, "BSP broadcast"

    @ac.rule(guard=lambda: sent < 4)
    def inject() -> None:
        size: ac.u11 = 65 if sent == 1 else 1024 if sent == 2 else 64
        link.send(Tile(x=0, y=0, dst=0, data=sent, length=size, counter=0))
        expected: ac.u8 = 0 if sent == 0 else 1 if sent == 1 else 3 if sent == 2 else 19
        assert tick == expected, "link busy"
        sent = sent + 1

    # Hold the first Tile until the second is already in flight.
    @ac.rule(guard=lambda: tick >= 2)
    def drain() -> None:
        packet = link.receive()
        assert packet.data[0:3] == received, "link order"
        expected: ac.u8 = (
            2 if received == 0 else 3 if received == 1 else 19 if received == 2 else 20
        )
        assert tick == expected, "link latency"
        received = received + 1

    @ac.rule
    def observe() -> None:
        if tick == 21:
            assert (sent == 4) & (received == 4), "link stalled"
        tick = tick + 1
