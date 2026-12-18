# ruff: noqa: F821, F823, F841, N802
"""Four independent PTO PEs and one shared PGAS endpoint."""

import pycircuit as ac

from dma import CoreRequests, Dma, DmaStatus
from pe import PE, Execution, Missing
from pgas import Agent, Injection, Network, PgasStatus


@ac.struct
class CoreStatus:
    done: ac.u1
    dma: DmaStatus
    pgas: PgasStatus
    pe0: Execution
    pe1: Execution
    pe2: Execution
    pe3: Execution


@ac.module
def MissingGroups(task: CoreRequests) -> ac.u8:
    return (
        Missing(task.pe0.ctrl)
        | Missing(task.pe1.ctrl)
        | Missing(task.pe2.ctrl)
        | Missing(task.pe3.ctrl)
    )


@ac.module
def Processor(
    task0: CoreRequests, own: ac.u6, net: Network, released: ac.u8
) -> tuple[Injection, CoreStatus]:
    task, dma_status = Dma(task0, pgas.outstanding, pgas.launched)
    tx, pgas = Agent(task, own, net)
    p0 = PE(
        task0.pe0.pto, task0.pe0.ctrl, task0.pe0.kind, dma_status.advance[0:1], released
    )
    p1 = PE(
        task0.pe1.pto, task0.pe1.ctrl, task0.pe1.kind, dma_status.advance[1:2], released
    )
    p2 = PE(
        task0.pe2.pto, task0.pe2.ctrl, task0.pe2.kind, dma_status.advance[2:3], released
    )
    p3 = PE(
        task0.pe3.pto, task0.pe3.ctrl, task0.pe3.kind, dma_status.advance[3:4], released
    )
    done = (
        p0.halted
        and p1.halted
        and p2.halted
        and p3.halted
        and not dma_status.busy
        and not pgas.queued
        and not pgas.serving
        and pgas.outstanding == 0
    )
    status = CoreStatus(
        done=1 if done else 0,
        dma=dma_status,
        pgas=pgas,
        pe0=p0,
        pe1=p1,
        pe2=p2,
        pe3=p3,
    )
    return tx, status


@ac.module
def Core(task0: CoreRequests, own: ac.u6, net: Network) -> tuple[Injection, CoreStatus]:
    # Standalone mode has only the four local participants.
    tx, status = Processor(task0, own, net, ~MissingGroups(task0))
    return tx, status
