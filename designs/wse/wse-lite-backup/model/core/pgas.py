# ruff: noqa: F821, F823, F841, N802
"""Tagged DMA requests and an independently progressing remote service."""

import pycircuit as ac

from config import PAYLOAD_BYTES
from memory import MemoryPort
from types import Access, DmaRow


@ac.struct
class Packet:
    # GET request, PUT data, GET data, PUT acknowledgement.
    kind: ac.u2
    source: ac.u6
    dest: ac.u6
    addr: ac.u32
    length: ac.u32
    last: ac.u1
    slot: ac.u3


@ac.struct
class Forward:
    # 0 idle, 1..4 north/east/south/west, 5 ejection.
    port: ac.u3
    packet: Packet


@ac.struct
class Injection:
    request: Packet
    response: Packet
    req_valid: ac.u1
    rsp_valid: ac.u1
    serving: ac.u1


@ac.struct
class Network:
    sent: Forward
    req_take: ac.u1
    rsp_take: ac.u1
    queued: ac.u1
    stalled: ac.u1
    requests: ac.u4
    responses: ac.u4


@ac.struct
class PgasStatus:
    outstanding: ac.u8
    launched: ac.u1
    serving: ac.u1
    queued: ac.u1
    stalled: ac.u1
    requests: ac.u4
    responses: ac.u4
    sent: Forward
    put_read: Access
    get_read: Access
    put_done: Access
    get_done: Access


@ac.module
def ReadStream(
    start: ac.u1, base: ac.u32, length: ac.u32, take: ac.u1
) -> tuple[Access, Access, ac.u1]:
    """One read per cycle. Retain the returned beat while its VC is blocked."""
    address: ac.u32 = 0
    remaining: ac.u32 = 0
    size = PAYLOAD_BYTES if remaining > PAYLOAD_BYTES else remaining[:6]
    advance = not data.valid or take
    read = Access(valid=1 if advance and remaining != 0 else 0, addr=address, size=size)
    data = MemoryPort(read, 1 if advance else 0)

    @ac.rule
    def stream() -> None:
        if start:
            address = base
            remaining = length
        elif read.valid:
            address = address + PAYLOAD_BYTES
            remaining = 0 if remaining <= PAYLOAD_BYTES else remaining - PAYLOAD_BYTES

    return read, data, 1 if remaining == 0 else 0


@ac.module
def Agent(
    inst: DmaRow,
    own: ac.u6,
    net: Network,
) -> tuple[Injection, PgasStatus]:
    incoming = net.sent
    request_taken = net.req_take
    response_taken = net.rsp_take
    # Four PEs share an injector. Each has two tags for outstanding rows.
    outstanding: ac.u8 = 0
    destinations: ac.table[8, ac.u32] = 0
    sending: ac.u1 = 0
    slot: ac.u3 = 0
    pending: ac.u1 = 0
    peer: ac.u6 = 0
    local: ac.u32 = 0
    remote: ac.u32 = 0
    length: ac.u32 = 0
    last_get: ac.u8 = 0
    # The responder serializes GET streams and the final PUT acknowledgement.
    service: ac.u2 = 0
    client: ac.u6 = 0
    origin: ac.u32 = 0
    reply_slot: ac.u3 = 0
    tag = ac.four_state("00000001") << inst.slot
    launch = (
        not sending and (outstanding & tag) == 0 and (inst.kind == 1 or inst.kind == 2)
    )
    packet = incoming.packet
    landed = incoming.port == 5
    get = landed and packet.kind == 0
    put = landed and packet.kind == 1
    data = landed and packet.kind == 2
    ack = landed and packet.kind == 3

    put_read, payload, put_last = ReadStream(
        1 if launch and inst.kind == 2 else 0,
        inst.local_addr,
        inst.length,
        request_taken,
    )
    get_read, reply, get_last = ReadStream(
        1 if get else 0, packet.addr, packet.length, response_taken
    )
    put_write = Access(valid=1 if put else 0, addr=packet.addr, size=packet.length[:6])
    get_write = Access(
        valid=1 if data else 0,
        addr=destinations[packet.slot] + packet.addr,
        size=packet.length[:6],
    )
    put_done = MemoryPort(put_write, 1)
    get_done = MemoryPort(get_write, 1)

    request = Packet(
        kind=0 if pending else 1,
        slot=slot,
        source=own,
        dest=peer,
        addr=remote if pending else remote + (payload.addr - local),
        length=(
            length
            if pending
            else ac.concat(ac.four_state("00000000000000000000000000"), payload.size)
        ),
        last=1 if pending else put_last,
    )
    response = Packet(
        kind=3 if service == 3 else 2,
        slot=reply_slot,
        source=own,
        dest=client,
        addr=reply.addr - origin if service == 1 else 0,
        length=(
            ac.concat(ac.four_state("00000000000000000000000000"), reply.size)
            if service == 1
            else 0
        ),
        last=1 if service == 3 else get_last,
    )

    # An ACK and the preceding cycle's final GET write can retire together.
    returned = ac.four_state("00000001") << packet.slot
    completed = (returned if ack else 0) | (last_get if get_done.valid else 0)

    @ac.rule
    def initiate() -> None:
        if launch:
            sending = 1
            slot = inst.slot
            destinations[inst.slot] = inst.local_addr
            peer = inst.peer
            local = inst.local_addr
            remote = inst.remote_addr
            length = inst.length
            pending = 1 if inst.kind == 1 else 0
        elif request_taken and (pending or payload.valid):
            pending = 0
            if request.last:
                sending = 0
        outstanding = (outstanding & ~completed) | (tag if launch else 0)
        last_get = returned if data and packet.last else 0

    @ac.rule
    def respond() -> None:
        if get:
            service = 1
            client = packet.source
            reply_slot = packet.slot
            origin = packet.addr
        elif put and packet.last:
            service = 2
            client = packet.source
            reply_slot = packet.slot
        elif service == 2 and put_done.valid:
            service = 3
        elif response_taken and response.last:
            service = 0

    tx = Injection(
        request=request,
        response=response,
        req_valid=pending | payload.valid,
        rsp_valid=1 if reply.valid or service == 3 else 0,
        serving=1 if service != 0 else 0,
    )
    status = PgasStatus(
        outstanding=outstanding,
        launched=1 if launch else 0,
        serving=tx.serving,
        queued=net.queued,
        stalled=net.stalled,
        requests=net.requests,
        responses=net.responses,
        sent=incoming,
        put_read=put_read,
        get_read=get_read,
        put_done=put_done,
        get_done=get_done,
    )
    return tx, status
