# ruff: noqa: F823, F841, N802
"""Stream a strided tile through the one-cycle read port and a bounded FIFO."""

import pycircuit as ac

from config import FIFO_DEPTH, PAYLOAD_BYTES
from types import Access, Flit, Ingress, TaskRequest


@ac.module
def Transmit(
    task: TaskRequest,
    own_id: ac.u6,
    epoch: ac.u8,
    begin: ac.u1,
    running: ac.u1,
    read_ready: ac.u1,
    read_done: Access,
    take: ac.u1,
) -> tuple[Access, Ingress, ac.u32, ac.u1, ac.u1]:
    rows_left: ac.u32 = 0
    src_row: ac.u32 = 0
    dst_row: ac.u32 = 0
    offset: ac.u32 = 0
    issued: ac.u32 = 0
    sent: ac.u32 = 0
    pending_dst: ac.u32 = 0

    # Reserve space for the read in flight even before it reaches the queue.
    outstanding = issued - sent
    request = running and rows_left != 0 and outstanding < FIFO_DEPTH
    remaining = task.row_bytes - offset
    size = PAYLOAD_BYTES if remaining > PAYLOAD_BYTES else remaining[:6]
    read = Access(valid=1 if request else 0, addr=src_row + offset, size=size)
    packet = Flit(
        opcode=task.opcode,
        red_op=task.red_op,
        dtype=task.dtype,
        epoch=epoch,
        source=own_id,
        segment=issued - 1,
        route=task.route,
        dst_addr=pending_dst,
        effective_bytes=read_done.size,
    )
    fifo = ac.queue[Flit](
        depth=FIFO_DEPTH,
        latency=1,
        ready_policy="local_occupancy",
        in_valid=read_done.valid & read_ready,
        in_data=packet,
        out_ready=take,
    )
    injection = Ingress(valid=fifo.valid, flit=fifo.data)
    drained = rows_left == 0 and outstanding == 0
    overflow = read_done.valid and not fifo.ready

    @ac.rule
    def issue() -> None:
        if begin:
            rows_left = task.row_count
            src_row = task.src_addr
            dst_row = task.dst_addr
            offset = 0
            issued = 0
        elif request and read_ready:
            pending_dst = dst_row + offset
            issued = issued + 1
            if remaining <= PAYLOAD_BYTES:
                rows_left = rows_left - 1
                src_row = src_row + task.src_stride
                dst_row = dst_row + task.dst_stride
                offset = 0
            else:
                offset = offset + PAYLOAD_BYTES

    @ac.rule
    def count_sent() -> None:
        if begin:
            sent = 0
        elif take:
            sent = sent + 1

    return read, injection, sent, 1 if drained else 0, 1 if overflow else 0
