# ruff: noqa: F821, F823, F841, N802
"""Per-output arbitration. Calendar, then PGAS replies, then requests."""

import pycircuit as ac

from config import FIFO_DEPTH, LINK_LATENCY
from pgas import Forward, Network, Packet
from core import CoreStatus, Processor
from dma import CoreRequests


@ac.module
def NextHop(own: ac.u6, dest: ac.u6) -> ac.u3:
    vertical = 1 if dest < own else (3 if dest > own else 5)
    return 2 if dest[:3] > own[:3] else (4 if dest[:3] < own[:3] else vertical)


@ac.struct
class Routes:
    local: ac.u3
    north: ac.u3
    east: ac.u3
    south: ac.u3
    west: ac.u3


def matches(a: ac.u3, b: ac.u3) -> ac.u1:
    return 1 if a == b else 0


def active(grant: ac.u5) -> ac.u1:
    return 1 if grant != 0 else 0


@ac.module
def Arbitrate(routes: Routes, waiting: ac.u5, port: ac.u3, space: ac.u1) -> ac.u5:
    # Each FIFO head has exactly one XY destination. Independent arbiters
    # therefore cannot consume the same flit twice.
    priority: ac.u5 = 31
    candidates = ac.concat(
        matches(routes.west, port),
        matches(routes.south, port),
        matches(routes.east, port),
        matches(routes.north, port),
        matches(routes.local, port),
    )
    eligible = waiting & candidates
    preferred = eligible & priority
    choices = preferred if preferred != 0 else eligible
    grant = (choices & (~choices + 1)) if space else 0

    @ac.rule
    def rotate() -> None:
        if grant != 0:
            priority = ~(grant | (grant - 1))

    return grant


@ac.struct
class ChannelView:
    used: ac.u5
    take: ac.u1
    pending: ac.u1
    north: Packet
    east: Packet
    south: Packet
    west: Packet
    local: Packet


def select_packet(
    grant: ac.u5,
    local: Packet,
    north: Packet,
    east: Packet,
    south: Packet,
    west: Packet,
) -> Packet:
    packet = north if grant[1:2] else local
    packet = east if grant[2:3] else packet
    packet = south if grant[3:4] else packet
    return west if grant[4:5] else packet


@ac.module
def Taken(n: ac.u5, e: ac.u5, s: ac.u5, w: ac.u5, local: ac.u5) -> ac.u5:
    return n | e | s | w | local


@ac.module
def Channel(
    own: ac.u6,
    reply: ac.u1,
    space: ac.u5,
    local: Packet,
    offer: ac.u1,
    north: Forward,
    east: Forward,
    south: Forward,
    west: Forward,
) -> tuple[ChannelView, ac.u4]:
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
    pn = n.data
    pe = e.data
    ps = s.data
    pw = w.data
    routes = Routes(
        local=NextHop(own, local.dest),
        north=NextHop(own, pn.dest),
        east=NextHop(own, pe.dest),
        south=NextHop(own, ps.dest),
        west=NextHop(own, pw.dest),
    )
    gn = Arbitrate(routes, waiting, 1, space[0:1])
    ge = Arbitrate(routes, waiting, 2, space[1:2])
    gs = Arbitrate(routes, waiting, 3, space[2:3])
    gw = Arbitrate(routes, waiting, 4, space[3:4])
    gl = Arbitrate(routes, waiting, 5, space[4:5])
    grant = Taken(gn, ge, gs, gw, gl)
    view = ChannelView(
        used=ac.concat(active(gl), active(gw), active(gs), active(ge), active(gn)),
        take=grant[0:1],
        pending=1 if waiting != 0 else 0,
        north=select_packet(gn, local, pn, pe, ps, pw),
        east=select_packet(ge, local, pn, pe, ps, pw),
        south=select_packet(gs, local, pn, pe, ps, pw),
        west=select_packet(gw, local, pn, pe, ps, pw),
        local=select_packet(gl, local, pn, pe, ps, pw),
    )
    return view, ready


def output(
    port: ac.u3, rsp: Packet, req: Packet, reply: ac.u1, request: ac.u1
) -> Forward:
    return Forward(port=port if reply or request else 0, packet=rsp if reply else req)


@ac.module
def Switch(
    rsp: ChannelView, req: ChannelView
) -> tuple[Forward, Forward, Forward, Forward, Network]:
    r = rsp.used
    q = req.used
    queued = req.pending | rsp.pending
    net = Network(
        sent=output(5, rsp.local, req.local, r[4:5], q[4:5]),
        req_take=req.take,
        rsp_take=rsp.take,
        requests=q[:4],
        responses=r[:4],
        queued=queued,
        stalled=1 if queued and (r | q) == 0 else 0,
    )
    return (
        output(1, rsp.north, req.north, r[0:1], q[0:1]),
        output(2, rsp.east, req.east, r[1:2], q[1:2]),
        output(3, rsp.south, req.south, r[2:3], q[2:3]),
        output(4, rsp.west, req.west, r[3:4], q[3:4]),
        net,
    )


@ac.module
def Station(
    requests: CoreRequests,
    cal_accepted: ac.u1,
    reserved: ac.u4,
    own: ac.u6,
    north: Forward,
    east: Forward,
    south: Forward,
    west: Forward,
    n_space: ac.u8,
    e_space: ac.u8,
    s_space: ac.u8,
    w_space: ac.u8,
    # Keep the global barrier reduction after the local inputs.
    released: ac.u8,
) -> tuple[Forward, Forward, Forward, Forward, ac.u8, CoreStatus]:
    tx, status = Processor(requests, own, net, released, cal_accepted)
    # Credits for the opposite port at each peer. Responses always have a sink.
    rsp_space = ac.concat(
        ac.four_state("1"), w_space[5:6], s_space[4:5], e_space[7:8], n_space[6:7]
    )
    req_space = ac.concat(
        ~tx.serving, w_space[1:2], s_space[0:1], e_space[3:4], n_space[2:3]
    )
    # One flit per physical output, even if several VCs have credit.
    available = ac.concat(ac.four_state("1"), ~reserved)
    rsp, rsp_credit = Channel(
        own,
        1,
        rsp_space & available,
        tx.response,
        tx.rsp_valid,
        north,
        east,
        south,
        west,
    )
    req, req_credit = Channel(
        own,
        0,
        req_space & available & ~rsp.used,
        tx.request,
        tx.req_valid,
        north,
        east,
        south,
        west,
    )
    n, e, s, w, net = Switch(rsp, req)
    return n, e, s, w, ac.concat(rsp_credit, req_credit), status
