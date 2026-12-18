# ruff: noqa: F821, F823, F841, N802
"""Four independent PTO PEs and one shared PGAS endpoint."""

import pycircuit as ac

from dma import CoreRequests, Dma, DmaStatus
from pe import PE, Execution
from pgas import Agent, Injection, Network, PgasStatus


@ac.struct
class CoreStatus:
    dma: DmaStatus
    pgas: PgasStatus
    pe0: Execution
    pe1: Execution
    pe2: Execution
    pe3: Execution


@ac.module
def Core(task0: CoreRequests, own: ac.u6, net: Network) -> tuple[Injection, CoreStatus]:
    task, dma_status = Dma(task0, pgas.outstanding, pgas.launched)
    tx, pgas = Agent(task, own, net)
    p0 = PE(task0.pe0.pto)
    p1 = PE(task0.pe1.pto)
    p2 = PE(task0.pe2.pto)
    p3 = PE(task0.pe3.pto)
    status = CoreStatus(
        dma=dma_status,
        pgas=pgas,
        pe0=p0,
        pe1=p1,
        pe2=p2,
        pe3=p3,
    )
    return tx, status
