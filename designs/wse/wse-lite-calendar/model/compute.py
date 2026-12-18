# ruff: noqa: F823, F841, N802
"""Local vector ADD timing on two read ports and one write port."""

import pycircuit as ac

from config import PAYLOAD_BYTES
from memory import MemoryPort
from reduce import ReduceUnit
from types import Access, AddTask


@ac.struct
class ComputeStatus:
    lhs: Access
    rhs: Access
    issue: Access
    write_req: Access
    write_done: Access


@ac.module
def ComputeCore(
    task: AddTask, begin: ac.u1, enabled: ac.u1
) -> tuple[ComputeStatus, ac.u1]:
    remaining: ac.u32 = 0
    offset = task.length - remaining
    size = PAYLOAD_BYTES if remaining > PAYLOAD_BYTES else remaining[:6]
    valid = 1 if remaining != 0 and enabled else 0
    lhs = Access(valid=valid, addr=task.lhs + offset, size=size)
    rhs = Access(valid=valid, addr=task.rhs + offset, size=size)
    a = MemoryPort(lhs, enabled)
    b = MemoryPort(rhs, enabled)
    # The paired responses enter the four-cycle arithmetic pipeline together.
    issue = Access(
        valid=a.valid & b.valid, addr=task.dst + (a.addr - task.lhs), size=a.size
    )
    write, busy = ReduceUnit(issue, enabled)
    done = MemoryPort(write, enabled)

    @ac.rule
    def advance() -> None:
        if begin:
            remaining = task.length
        elif valid != 0:
            remaining = 0 if remaining <= PAYLOAD_BYTES else remaining - PAYLOAD_BYTES

    status = ComputeStatus(
        lhs=lhs, rhs=rhs, issue=issue, write_req=write, write_done=done
    )
    return status, 1 if remaining != 0 or busy or done.valid else 0
