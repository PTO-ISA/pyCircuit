"""Observe two autonomous kernels exchanging Tiles and computed replies."""

# ruff: noqa: F823, N802 -- captured state and System name.
import pycircuit as ac
from wse.model.isa import halt
from wse.model.mesh import Mesh
from wse.model.node import ProgramWord
from wse.workloads.persistent import consumer, producer


# ndf: verifies=WSE-VER-001,WSE-VER-003
@ac.system
def Exercise():
    # The first 32 cycles populate both instruction tables before execution.
    tick: ac.u8 = 0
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
        if tick < 32:
            pcs = pa | pb | n1.pc | n2.pc | n3.pc | n4.pc | n5.pc | n6.pc | n7.pc
            assert pcs == 0, "executed during program load"
        # C1 takes slots 10 → 14 → 19 → 21 → 26. Its second Tile follows
        # five cycles later and writes words 32..35. Round two follows at +70.
        if (cycle == 35) | (cycle == 105):
            assert (pa == 8) & (pb == 2), "early wakeup"
            assert cb[1] == (1 if cycle == 35 else 3), "partial Tile counted"
        if (cycle == 36) | (cycle == 106):
            assert cb[1] == (2 if cycle == 36 else 4), "final word did not notify"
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
