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
    local_dest: ac.u6,
    north_dest: ac.u6,
    east_dest: ac.u6,
    south_dest: ac.u6,
    west_dest: ac.u6,
) -> tuple[ac.u3, ac.u5]:
    priority: ac.u5 = 31
    lp = NextHop(own, local_dest, space)
    np = NextHop(own, north_dest, space)
    ep = NextHop(own, east_dest, space)
    sp = NextHop(own, south_dest, space)
    wp = NextHop(own, west_dest, space)
    eligible = waiting & ac.concat(
        CanSend(wp), CanSend(sp), CanSend(ep), CanSend(np), CanSend(lp)
    )
    # Round robin over routable heads only. Never hold a switch on a stall.
    preferred = eligible & priority
    choices = preferred if preferred != 0 else eligible
    grant = (choices & (~choices + 1)) if enabled else 0
    port = (
        wp
        if grant[4:5]
        else (sp if grant[3:4] else (ep if grant[2:3] else (np if grant[1:2] else lp)))
    )

    @ac.rule
    def rotate() -> None:
        if grant != 0:
            priority = ~(grant | (grant - 1))

    return port if grant != 0 else 0, grant


@ac.struct
class ChannelView:
    port: ac.u3
    grant: ac.u5
    pending: ac.u1
    north: Packet
    east: Packet
    south: Packet
    west: Packet


@ac.module
def Channel(
    own: ac.u6,
    reply: ac.u1,
    enabled: ac.u1,
    space: ac.u5,
    local_dest: ac.u6,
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
    # Only the destinations participate in arbitration. The switch selects
    # the whole packet from the same FIFO heads using the winning grant.
    pn = n.data
    pe = e.data
    ps = s.data
    pw = w.data
    port, grant = Arbitrate(
        own, enabled, space, waiting, local_dest, pn.dest, pe.dest, ps.dest, pw.dest
    )
    view = ChannelView(
        port=port,
        grant=grant,
        pending=1 if waiting != 0 else 0,
        north=pn,
        east=pe,
        south=ps,
        west=pw,
    )
    return view, ready


def select_packet(ch: ChannelView, local: Packet) -> Packet:
    grant = ch.grant
    packet = ch.north if grant[1:2] else local
    packet = ch.east if grant[2:3] else packet
    packet = ch.south if grant[3:4] else packet
    return ch.west if grant[4:5] else packet


@ac.module
def Switch(tx: Injection, rsp: ChannelView, req: ChannelView) -> Network:
    response = Forward(port=rsp.port, packet=select_packet(rsp, tx.response))
    request = Forward(port=req.port, packet=select_packet(req, tx.request))
    sent = response if rsp.port != 0 else request
    queued = req.pending | rsp.pending
    return Network(
        sent=sent,
        req_take=req.grant[0:1],
        rsp_take=rsp.grant[0:1],
        queued=queued,
        stalled=1 if queued and sent.port == 0 else 0,
    )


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
    # Credits for the opposite port at each peer. Responses always have a sink.
    rsp_space = ac.concat(
        ac.four_state("1"), w_space[5:6], s_space[4:5], e_space[7:8], n_space[6:7]
    )
    req_space = ac.concat(
        ~tx.serving, w_space[1:2], s_space[0:1], e_space[3:4], n_space[2:3]
    )
    rsp, rsp_credit = Channel(
        own, 1, 1, rsp_space, tx.response.dest, tx.rsp_valid, north, east, south, west
    )
    req, req_credit = Channel(
        own,
        0,
        1 if rsp.port == 0 else 0,
        req_space,
        tx.request.dest,
        tx.req_valid,
        north,
        east,
        south,
        west,
    )
    net = Switch(tx, rsp, req)
    return net.sent, ac.concat(rsp_credit, req_credit), status
