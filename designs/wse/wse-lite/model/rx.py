# ruff: noqa: F823, F841, N802
"""Validate ordered streams before posting writes and count only committed bytes."""

import pycircuit as ac

from config import FIFO_DEPTH, NODES, PAYLOAD_BYTES
from types import Access, Flit, Ingress, TaskRequest


@ac.module
def Receive(
    task: TaskRequest,
    own_id: ac.u6,
    epoch: ac.u8,
    begin: ac.u1,
    posted: ac.u1,
    delivery: Ingress,
    take: ac.u1,
    write_ready: ac.u1,
    write_done: Access,
) -> tuple[Access, ac.u32, ac.u1, ac.u3]:
    # A route is a tree, so every source has one ordered path to this sink.
    # Only the seen mask needs clearing between epochs.
    seen: ac.bits[64] = 0
    next_segment: ac.table[64, ac.u32] = 0
    remote: ac.u1 = 0
    committed: ac.u32 = 0

    fifo = ac.queue[Flit](
        depth=FIFO_DEPTH,
        latency=1,
        ready_policy="local_occupancy",
        in_valid=take,
        in_data=delivery.flit,
        out_ready=write_ready,
    )
    packet = fifo.data
    source = packet.source
    first = ((seen >> source) & 1) == 0
    expected = 0 if first else next_segment[source]
    fresh = packet.segment == expected
    size = ac.concat(
        ac.four_state("00000000000000000000000000"), packet.effective_bytes
    )
    offset = packet.dst_addr - task.rx_base
    bad_address = (
        packet.dst_addr < task.rx_base
        or offset >= task.rx_capacity
        or size > task.rx_capacity - offset
        or size == 0
        or size > PAYLOAD_BYTES
    )
    bad_stream = (
        not posted
        or source >= NODES
        or packet.opcode != task.opcode
        or packet.red_op != task.red_op
        or packet.dtype != task.dtype
    )
    # Include the preceding write completing on this edge in the limit check.
    account = write_done.valid and remote
    total = (
        committed
        + ac.concat(ac.four_state("00000000000000000000000000"), write_done.size)
        if account
        else committed
    )
    excess = fresh and source != own_id and size > task.expected_bytes - total
    problem = (
        2
        if bad_stream
        else (
            3
            if packet.epoch != epoch
            else (
                4
                if bad_address
                else 5 if packet.segment > expected else 6 if excess else 0
            )
        )
    )
    code = 7 if delivery.valid and not fifo.ready else (problem if fifo.valid else 0)
    write = Access(
        valid=fifo.valid & fresh,
        addr=packet.dst_addr,
        size=packet.effective_bytes,
    )
    drained = not fifo.valid and not write_done.valid and not delivery.valid

    @ac.rule
    def accept() -> None:
        if begin:
            seen = 0
        elif write.valid and write_ready:
            one: ac.u64 = 1
            seen = seen | (one << source)
            next_segment[source] = packet.segment + 1
            remote = 1 if source != own_id else 0

    @ac.rule
    def count_commits() -> None:
        if begin:
            committed = 0
        elif account and write_ready:
            committed = total

    return write, committed, 1 if drained else 0, code
