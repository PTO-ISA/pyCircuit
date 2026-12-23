# ruff: noqa: F821, F823, F841, N802
"""Calendar endpoint owned by PE 0. Count actual writebacks, including self."""

import pycircuit as ac

from align import DomainStatus
from pe import SyncCommand
from config import NODES, ROUTE_BITS
from memory import VirtualMemory
from reduce import ReduceUnit
from rx import Receive
from tx import Transmit
from types import Access, Ingress, TaskRequest


@ac.struct
class NodeStatus:
    ready: ac.u1
    phase: ac.u4
    epoch: ac.u8
    tx_sent: ac.u32
    rx_bytes: ac.u32
    rx_posted: ac.u1
    comm_done: ac.u1
    done: ac.u1
    fault: ac.u1
    problem: ac.u3
    read_req: Access
    read_done: Access
    write_req: Access
    write_done: Access


@ac.module
def Node(
    request: TaskRequest,
    ctrl: SyncCommand,
    domain: DomainStatus,
    own_id: ac.u6,
    own_bit: ac.bits[NODES],
    tx_take: ac.u1,
    delivery: Ingress,
    rx_take: ac.u1,
    faults: ac.bits[NODES],
    path_mask: ac.bits[ROUTE_BITS],
) -> tuple[Ingress, NodeStatus, ac.u1, ac.u1, ac.u1]:
    task: TaskRequest = TaskRequest(
        valid=0,
        opcode=0,
        red_op=0,
        dtype=0,
        route=0,
        src_addr=0,
        dst_addr=0,
        row_count=0,
        row_bytes=0,
        src_stride=0,
        dst_stride=0,
        rx_base=0,
        rx_capacity=0,
        local_addr=0,
        expected_bytes=0,
        expected_total=0,
        fence=0,
    )
    phase: ac.u4 = 0
    epochs: ac.table[8, ac.u8] = 0
    epoch = epochs[domain.opcode]
    ready = phase == 0 and domain.phase == 0 and (domain.members & own_bit) != 0
    source_path = (task.route >> ac.concat(own_id, ac.four_state("0"))) & 2
    reducing = task.opcode >= 2 and task.opcode <= 4
    request_bad = (
        task.opcode != domain.opcode
        or (reducing and (task.red_op == 0 or task.red_op > 4 or task.dtype != 1))
        or (not reducing and task.red_op != 0)
        or task.expected_bytes > task.rx_capacity
        or (reducing and task.row_count != 0 and task.expected_bytes != 0)
        or (
            task.rx_capacity != 0
            and task.rx_base + (task.rx_capacity - 1) < task.rx_base
        )
        or (
            task.row_count != 0
            and (
                task.row_bytes == 0
                or task.src_stride < task.row_bytes
                or task.dst_stride < task.row_bytes
                or source_path == 0
                or (((task.route << 1) & path_mask) & ~task.route) != 0
            )
        )
    )
    begin = phase == 3
    posted = phase >= 4 and phase <= 6
    # A reduction sink owns the single read port for this round. Copy
    # traffic can still send and receive simultaneously on the 1R1W memory.
    sink = task.red_op != 0 and task.row_count == 0
    tx_done = Access(
        valid=0 if sink else read_done.valid, addr=read_done.addr, size=read_done.size
    )
    tx_read, injection, sent, tx_empty, overflow = Transmit(
        task,
        own_id,
        epoch,
        1 if begin else 0,
        1 if phase == 4 else 0,
        read_ready,
        tx_done,
        tx_take,
    )
    landing, pending_dst, received, rx_empty, rx_error = Receive(
        task,
        own_id,
        epoch,
        1 if begin else 0,
        1 if posted else 0,
        delivery,
        rx_take,
        write_ready,
        write_done,
    )
    read_req = landing if sink else tx_read
    writeback = Access(
        valid=read_done.valid if sink else 0, addr=pending_dst, size=read_done.size
    )
    result, busy = ReduceUnit(writeback, write_ready)
    write_req = result if sink else landing
    read_done, write_done, read_ready, write_ready = VirtualMemory(
        read_req, write_req, 1 if faults == 0 else 0
    )
    # PE 0 posts the full RX/TX descriptor, then joins the collective.
    # A late wait may refer to an already retired generation.
    current = ctrl.offset == domain.sequence
    post = ctrl.kind == 5 and current and request.valid and ready
    join = ctrl.kind == 6 and current and (phase == 1 or phase == 2)
    retired = ctrl.offset < domain.sequence or (current and domain.opcode == 0)
    drained = phase == 5 or phase == 6
    received_all = posted and rx_empty and not busy and received == task.expected_bytes
    local_done = (ctrl.value == 0 and received_all) or (ctrl.value == 1 and drained)
    waited = ctrl.kind == 7 and (
        retired or (current and (local_done or (ctrl.value == 2 and domain.retire)))
    )
    accepted = post or (join and domain.release) or waited
    # A fenced POST holds retirement until PE 0 reaches its round wait.
    computed = ctrl.kind == 7 and current and ctrl.value == 2
    problem = 1 if phase == 1 and request_bad else (7 if overflow else rx_error)
    status = NodeStatus(
        ready=1 if ready else 0,
        phase=phase,
        epoch=epoch,
        tx_sent=sent,
        rx_bytes=received,
        rx_posted=1 if posted else 0,
        comm_done=1 if phase == 6 else 0,
        done=1 if phase == 6 and (not task.fence or computed) else 0,
        fault=1 if phase == 7 else 0,
        problem=problem,
        read_req=read_req,
        read_done=read_done,
        write_req=write_req,
        write_done=write_done,
    )

    @ac.rule
    def execute() -> None:
        if faults != 0:
            phase = 7
        elif phase == 0:
            if post:
                task = request
                phase = 1
        elif phase == 1 or phase == 2:
            # The last reporter can see its acknowledgement and release together.
            if domain.release:
                epochs[domain.opcode] = 1 if epoch == 255 else epoch + 1
                phase = 3
            elif (domain.seen & own_bit) != 0:
                phase = 2
        elif phase == 3:
            phase = 4
        elif phase == 4:
            if tx_empty:
                phase = 5
        elif phase == 5:
            if received_all:
                phase = 6
        elif phase == 6:
            if domain.retire:
                phase = 0

    return (
        injection,
        status,
        1 if phase == 1 and join else 0,
        1 if problem != 0 else 0,
        1 if accepted else 0,
    )
