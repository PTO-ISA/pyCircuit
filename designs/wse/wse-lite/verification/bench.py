"""Observe two autonomous kernels exchanging Tiles and computed replies."""

# ruff: noqa: F823, N802 -- captured state and System name.
import pycircuit as ac
from wse.kernel import fetch
from wse.mesh import Mesh
from wse.node import ProgramWord


# ndf: verifies=WSE-VER-001,WSE-VER-003
@ac.system
def Exercise():
    # The first 32 cycles populate both instruction tables before execution.
    tick: ac.u8 = 0
    address = tick[0:5]
    a = ProgramWord(loading=tick < 32, address=address, instruction=fetch(0, address))
    b = ProgramWord(loading=tick < 32, address=address, instruction=fetch(1, address))
    # Both intermediate cores halt immediately. Their routers remain active.
    idle = ProgramWord(loading=tick < 32, address=address, instruction=fetch(0, 31))
    sender, east, south, receiver = Mesh(a, idle, idle, b)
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
            assert (
                (pa == 0) & (pb == 0) & (east.pc == 0) & (south.pc == 0)
            ), "executed during program load"
        # First C1 injection at 9, X at 10, Y at 11. SRAM writes start
        # at 12 and 15. The last word commits at 18, then 36 cycles later.
        if (cycle == 18) | (cycle == 54):
            assert (pa == 8) & (pb == 2), "early wakeup"
            assert cb[1] == (1 if cycle == 18 else 3), "partial Tile counted"
        if (cycle == 19) | (cycle == 55):
            assert cb[1] == (2 if cycle == 19 else 4), "final word did not notify"
        if pb == 6:
            assert cb[1] == rb[0][0:32], "consumer missed its target"
            assert rb[1] == (1 if rb[0] == 2 else 2), "round data"
            assert rb[2] == 0xAABBFFEE, "masked tail"
            assert rb[3] == 0xDEADBEEF, "last word"
        if pa == 10:
            assert ca[2] == ra[2][0:32], "reply count"
            assert ra[3] == ra[2] + 100, "computed reply"
        if cycle == 95:
            assert east.halted & south.halted, "intermediate core running"
            transit: ac.u32 = 0
            for i in range(4):
                transit = transit | east.counts[i] | south.counts[i]
            assert transit == 0, "transit notified"
            assert sender.halted & receiver.halted, "kernel stalled"
            assert (pa == 15) & (pb == 17), "unexpected HALT address"
            assert (ca[2] == 2) & (cb[1] == 4) & (cb[0] == 1)
            assert (ca[1] == 0) & (cb[2] == 0), "sender notified itself"
            assert ra[4] == 204, "local store and load"
            assert (rb[5] == 1) & (rb[6] == 0) & (rb[7] == 2), "WaitAny"
            ac.log("info", "WSE-Lite complete", cb[1], ca[2], ra[4][0:32])
        tick = tick + 1
