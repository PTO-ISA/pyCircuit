# ruff: noqa: F821, F823, N802
"""One shared DMA router and one local vector engine per Core."""

import pycircuit as ac

from compute import ComputeCore, ComputeStatus
from noc import PgasRouter
from pgas import Forward, PgasStatus
from dma import CoreRequests, Dma, DmaStatus


@ac.struct
class NodeStatus:
    dma: DmaStatus
    computing: ac.u1
    pgas: PgasStatus
    compute: ComputeStatus


@ac.module
def Node(
    requests: CoreRequests,
    own: ac.u6,
    north: Forward,
    east: Forward,
    south: Forward,
    west: Forward,
    n_space: ac.u8,
    e_space: ac.u8,
    s_space: ac.u8,
    w_space: ac.u8,
) -> tuple[Forward, ac.u8, NodeStatus]:
    task, dma_status = Dma(requests, pgas.outstanding, pgas.launched, computing)
    sent, credit, pgas = PgasRouter(
        task, own, north, east, south, west, n_space, e_space, s_space, w_space
    )
    start = task.kind == 3
    compute, computing = ComputeCore(task.add, 1 if start else 0)
    status = NodeStatus(
        dma=dma_status,
        computing=computing,
        pgas=pgas,
        compute=compute,
    )
    return sent, credit, status
