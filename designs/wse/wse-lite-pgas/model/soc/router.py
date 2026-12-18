# ruff: noqa: F821, F823, F841, N802
"""One switch traversal per router and cycle, replies before requests."""

import pycircuit as ac

from config import FIFO_DEPTH, LINK_LATENCY
from pgas import Forward, Injection, Network, Packet
from core import CoreStatus, Processor
from dma import CoreRequests


@ac.module
def NextHop(own: ac.u6, dest: ac.u6, space: ac.u5) -> ac.u3:
    # Row-major IDs on eight columns. Complete X before starting Y.
    east = 2 if space[1:2] else 0
    west = 4 if space[3:4] else 0
    north = 1 if space[0:1] else 0
    south = 3 if space[2:3] else 0
    local = 5 if space[4:5] else 0
    vertical = north if dest < own else (south if dest > own else local)
    return east if dest[:3] > own[:3] else (west if dest[:3] < own[:3] else vertical)


@ac.module
def CanSend(port: ac.u3) -> ac.u1:
    return 1 if port != 0 else 0


@ac.module
def Arbitrate(
    own: ac.u6,
    enabled: ac.u1,
    space: ac.u5,
    waiting: ac.u5,
    local: Packet,
    pn: Packet,
    pe: Packet,
    ps: Packet,
    pw: Packet,
) -> tuple[Forward, ac.u5]:
    priority: ac.u5 = 31
    lp = NextHop(own, local.dest, space)
    np = NextHop(own, pn.dest, space)
    ep = NextHop(own, pe.dest, space)
    sp = NextHop(own, ps.dest, space)
    wp = NextHop(own, pw.dest, space)
    eligible = waiting & ac.concat(
        CanSend(wp), CanSend(sp), CanSend(ep), CanSend(np), CanSend(lp)
    )
    # Round robin over routable heads only. Never hold a switch on a stall.
    preferred = eligible & priority
    choices = preferred if preferred != 0 else eligible
    grant = (choices & (~choices + 1)) if enabled else 0
    packet = (
        pw
        if grant[4:5]
        else (
            ps if grant[3:4] else (pe if grant[2:3] else (pn if grant[1:2] else local))
        )
    )
    port = (
        wp
        if grant[4:5]
        else (sp if grant[3:4] else (ep if grant[2:3] else (np if grant[1:2] else lp)))
    )
    sent = Forward(port=port if grant != 0 else 0, packet=packet)

    @ac.rule
    def rotate() -> None:
        if grant != 0:
            priority = ~(grant | (grant - 1))

    return sent, grant


@ac.module
def Channel(
    own: ac.u6,
    reply: ac.u1,
    enabled: ac.u1,
    space: ac.u5,
    local: Packet,
    offer: ac.u1,
    north: Forward,
    east: Forward,
    south: Forward,
    west: Forward,
) -> tuple[Forward, ac.u4, ac.u1, ac.u1]:
    # Each ingress FIFO is the corresponding one-cycle directed link.
    n = ac.queue[Packet](
        depth=FIFO_DEPTH,
        latency=LINK_LATENCY,
        ready_policy="local_occupancy",
        in_valid=north.port == 3 and north.packet.kind[1:2] == reply,
        in_data=north.packet,
        out_ready=grant[1:2],
    )
    e = ac.queue[Packet](
        depth=FIFO_DEPTH,
        latency=LINK_LATENCY,
        ready_policy="local_occupancy",
        in_valid=east.port == 4 and east.packet.kind[1:2] == reply,
        in_data=east.packet,
        out_ready=grant[2:3],
    )
    s = ac.queue[Packet](
        depth=FIFO_DEPTH,
        latency=LINK_LATENCY,
        ready_policy="local_occupancy",
        in_valid=south.port == 1 and south.packet.kind[1:2] == reply,
        in_data=south.packet,
        out_ready=grant[3:4],
    )
    w = ac.queue[Packet](
        depth=FIFO_DEPTH,
        latency=LINK_LATENCY,
        ready_policy="local_occupancy",
        in_valid=west.port == 2 and west.packet.kind[1:2] == reply,
        in_data=west.packet,
        out_ready=grant[4:5],
    )
    ready = ac.concat(w.ready, s.ready, e.ready, n.ready)
    waiting = ac.concat(w.valid, s.valid, e.valid, n.valid, offer)
    sent, grant = Arbitrate(
        own, enabled, space, waiting, local, n.data, e.data, s.data, w.data
    )
    return sent, ready, grant[0:1], 1 if waiting != 0 else 0


@ac.module
def Select(rsp: Forward, req: Forward) -> Forward:
    return rsp if rsp.port != 0 else req


@ac.module
def PgasRouter(
    tx: Injection,
    own: ac.u6,
    north: Forward,
    east: Forward,
    south: Forward,
    west: Forward,
    n_space: ac.u8,
    e_space: ac.u8,
    s_space: ac.u8,
    w_space: ac.u8,
) -> tuple[Forward, ac.u8, Network]:
    # Credits for the opposite port at each peer. Responses always have a sink.
    rsp_space = ac.concat(
        ac.four_state("1"), w_space[5:6], s_space[4:5], e_space[7:8], n_space[6:7]
    )
    req_space = ac.concat(
        ~tx.serving, w_space[1:2], s_space[0:1], e_space[3:4], n_space[2:3]
    )
    rsp, rsp_credit, rsp_take, rsp_pending = Channel(
        own, 1, 1, rsp_space, tx.response, tx.rsp_valid, north, east, south, west
    )
    req, req_credit, req_take, req_pending = Channel(
        own,
        0,
        1 if rsp.port == 0 else 0,
        req_space,
        tx.request,
        tx.req_valid,
        north,
        east,
        south,
        west,
    )
    sent = Select(rsp, req)
    queued = req_pending | rsp_pending
    net = Network(
        sent=sent,
        req_take=req_take,
        rsp_take=rsp_take,
        queued=queued,
        stalled=1 if queued and sent.port == 0 else 0,
    )
    return sent, ac.concat(rsp_credit, req_credit), net


@ac.module
def Node(
    requests: CoreRequests,
    released: ac.u8,
    own: ac.u6,
    north: Forward,
    east: Forward,
    south: Forward,
    west: Forward,
    n_space: ac.u8,
    e_space: ac.u8,
    s_space: ac.u8,
    w_space: ac.u8,
) -> tuple[Forward, ac.u8, CoreStatus]:
    tx, status = Processor(requests, own, net, released)
    sent, credit, net = PgasRouter(
        tx, own, north, east, south, west, n_space, e_space, s_space, w_space
    )
    return sent, credit, status
