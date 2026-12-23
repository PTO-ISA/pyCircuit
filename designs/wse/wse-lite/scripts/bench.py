"""Observe two autonomous kernels exchanging Tiles and computed replies."""

# ruff: noqa: F823, N802 -- captured state and System name.
import pycircuit as ac
from wse.model.isa import halt
from wse.model.mesh import Mesh
from wse.model.node import ProgramWord
from wse.model.router import Link, Tile
from wse.workloads.persistent import consumer, producer


# ndf: verifies=WSE-VER-001,WSE-VER-003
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

    # The first 32 cycles populate both instruction tables before execution.
    address = tick[0:5]
    a = ProgramWord(loading=tick < 32, address=address, instruction=producer(address))
    b = ProgramWord(loading=tick < 32, address=address, instruction=consumer(address))
    # Idle cores halt immediately. Their routers remain active.
    idle = ProgramWord(loading=tick < 32, address=address, instruction=halt())
    sender, n1, n2, n3, n4, n5, n6, n7, receiver = Mesh(
        a, idle, idle, idle, idle, idle, idle, idle, b
    )
    pa = sender.pc
    ra = sender.regs
    ca = sender.counts
    pb = receiver.pc
    rb = receiver.regs
    cb = receiver.counts

    @ac.rule
    def observe() -> None:
        cycle = tick - 32
        if tick == 21:
            assert (sent == 4) & (received == 4), "link stalled"
        if tick < 32:
            pcs = pa | pb | n1.pc | n2.pc | n3.pc | n4.pc | n5.pc | n6.pc | n7.pc
            assert pcs == 0, "executed during program load"
        # C1 takes slots 10 → 14 → 19 → 21 → 26. Its second Tile follows
        # five cycles later and writes one SRAM row at 32. Round two follows at +65.
        if (cycle == 32) | (cycle == 97):
            assert (pa == 8) & (pb == 2), "early wakeup"
            assert cb[1] == (1 if cycle == 32 else 3), "partial Tile counted"
        if (cycle == 33) | (cycle == 98):
            assert cb[1] == (2 if cycle == 33 else 4), "final row did not notify"
        if pb == 6:
            assert cb[1] == rb[0][0:32], "consumer missed its target"
            assert rb[1] == (1 if rb[0] == 2 else 2), "round data"
            assert rb[2] == 0xAABBFFEE, "masked tail"
            assert rb[3] == 0xDEADBEEF, "last word"
        if pa == 10:
            assert ca[2] == ra[2][0:32], "reply count"
            assert ra[3] == ra[2] + 100, "computed reply"
        if cycle == 159:
            assert (
                n1.halted
                & n2.halted
                & n3.halted
                & n4.halted
                & n5.halted
                & n6.halted
                & n7.halted
            ), "intermediate core running"
            transit: ac.u32 = 0
            for i in range(4):
                transit = (
                    transit
                    | n1.counts[i]
                    | n2.counts[i]
                    | n3.counts[i]
                    | n4.counts[i]
                    | n5.counts[i]
                    | n6.counts[i]
                    | n7.counts[i]
                )
            assert transit == 0, "transit notified"
            assert sender.halted & receiver.halted, "kernel stalled"
            assert (pa == 15) & (pb == 17), "unexpected HALT address"
            assert (ca[2] == 2) & (cb[1] == 4) & (cb[0] == 1)
            assert (ca[1] == 0) & (cb[2] == 0), "sender notified itself"
            assert ra[4] == 204, "local store and load"
            assert (rb[5] == 1) & (rb[6] == 0) & (rb[7] == 2), "WaitAny"
            ac.log("info", "WSE-Lite complete", cb[1], ca[2], ra[4][0:32])
        tick = tick + 1
