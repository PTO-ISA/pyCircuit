"""Observe two autonomous kernels exchanging Tiles and computed replies."""

# ruff: noqa: F823, N802 -- captured state and System name.
import pycircuit as ac
from wse.node import Link, Node


# ndf: verifies=WSE-VER-001
@ac.system
def Exercise():
    forward = Link()
    reverse = Link()
    pa, ra, ca = Node(0, forward, reverse)
    pb, rb, cb = Node(1, reverse, forward)
    cycle: ac.u7 = 0

    @ac.rule
    def observe() -> None:
        # Cycle 7 issues the first Tile. TX and link take two cycles,
        # then six word writes commit through cycle 14. The loop takes 31 cycles.
        if (cycle == 14) | (cycle == 45):
            assert (pa == 8) & (pb == 2), "early wakeup"
            assert cb[1] == (1 if cycle == 14 else 3), "partial Tile counted"
        if (cycle == 15) | (cycle == 46):
            assert cb[1] == (2 if cycle == 15 else 4), "final word did not notify"
        if pb == 6:
            assert cb[1] == rb[0][0:32], "consumer missed its target"
            assert rb[1] == (1 if rb[0] == 2 else 2), "round data"
            assert rb[2] == 0xAABBFFEE, "masked tail"
            assert rb[3] == 0xDEADBEEF, "last word"
        if pa == 10:
            assert ca[2] == ra[2][0:32], "reply count"
            assert ra[3] == ra[2] + 100, "computed reply"
        if cycle == 79:
            assert (pa == 15) & (pb == 17), "kernel stalled"
            assert (ca[2] == 2) & (cb[1] == 4) & (cb[0] == 1)
            assert (ca[1] == 0) & (cb[2] == 0), "sender notified itself"
            assert ra[4] == 204, "local store and load"
            assert (rb[5] == 1) & (rb[6] == 0) & (rb[7] == 2), "WaitAny"
            ac.log("info", "WSE-Lite complete", cb[1], ca[2], ra[4][0:32])
        cycle = cycle + 1
