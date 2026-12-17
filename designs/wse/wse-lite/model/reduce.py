# ruff: noqa: F823, F841, N802
"""Four-cycle reduction pipeline, accepting one local operand per cycle."""

import pycircuit as ac

from types import Access


@ac.module
def ReduceUnit(writeback: Access, enabled: ac.u1) -> tuple[Access, ac.u1]:
    # Carry the result address and tail length through all four stages.
    # Each entry represents a flit, including bubbles between rows or sources.
    stage1: Access = Access(valid=0, addr=0, size=0)
    stage2: Access = Access(valid=0, addr=0, size=0)
    stage3: Access = Access(valid=0, addr=0, size=0)
    stage4: Access = Access(valid=0, addr=0, size=0)

    @ac.rule
    def advance() -> None:
        if enabled:
            stage4 = stage3
            stage3 = stage2
            stage2 = stage1
            stage1 = writeback

    busy = writeback.valid | stage1.valid | stage2.valid | stage3.valid | stage4.valid
    return stage4, busy
