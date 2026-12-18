# ruff: noqa: F823, F841, N802
"""Local vector ADD timing on two read ports and one write port."""

import pycircuit as ac

from config import PAYLOAD_BYTES
from memory import MemoryPort
from types import Access, AddTask


@ac.struct
class ComputeStatus:
    lhs: Access
    rhs: Access
    issue: Access
    write_req: Access
    write_done: Access


@ac.module
def AddPipeline(writeback: Access) -> tuple[Access, ac.u1]:
    # Carry the result address and tail length through all four stages.
    stage1: Access = Access(valid=0, addr=0, size=0)
    stage2: Access = Access(valid=0, addr=0, size=0)
    stage3: Access = Access(valid=0, addr=0, size=0)
    stage4: Access = Access(valid=0, addr=0, size=0)

    @ac.rule
    def advance() -> None:
        stage4 = stage3
        stage3 = stage2
        stage2 = stage1
        stage1 = writeback

    busy = writeback.valid | stage1.valid | stage2.valid | stage3.valid | stage4.valid
    return stage4, busy


@ac.module
def ComputeCore(descriptor: AddTask, begin: ac.u1) -> tuple[ComputeStatus, ac.u1]:
    task: AddTask = AddTask(lhs=0, rhs=0, dst=0, length=0)
    remaining: ac.u32 = 0
    offset = task.length - remaining
    size = PAYLOAD_BYTES if remaining > PAYLOAD_BYTES else remaining[:6]
    valid = 1 if remaining != 0 else 0
    lhs = Access(valid=valid, addr=task.lhs + offset, size=size)
    rhs = Access(valid=valid, addr=task.rhs + offset, size=size)
    a = MemoryPort(lhs, 1)
    b = MemoryPort(rhs, 1)
    # The paired responses enter the four-cycle arithmetic pipeline together.
    issue = Access(
        valid=a.valid & b.valid, addr=task.dst + (a.addr - task.lhs), size=a.size
    )
    write, busy = AddPipeline(issue)
    done = MemoryPort(write, 1)

    @ac.rule
    def advance() -> None:
        if begin:
            task = descriptor
            remaining = descriptor.length
        elif valid != 0:
            remaining = 0 if remaining <= PAYLOAD_BYTES else remaining - PAYLOAD_BYTES

    status = ComputeStatus(
        lhs=lhs, rhs=rhs, issue=issue, write_req=write, write_done=done
    )
    return status, 1 if remaining != 0 or busy or done.valid else 0
