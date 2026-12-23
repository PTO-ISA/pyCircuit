"""Check Link timing independently of the Mesh router rotation."""

# ruff: noqa: F823, N802 -- captured state and System name.
import pycircuit as ac
from wse.model.router import Link, Tile


# ndf: verifies=WSE-VER-004
@ac.system
def Exercise():
    tick: ac.u8 = 0
    # Exercise one Link every cycle, independently of Router input rotation.
    link = Link()
    sent: ac.u3 = 0
    received: ac.u3 = 0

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
