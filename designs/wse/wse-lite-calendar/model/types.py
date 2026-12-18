"""Descriptor, wire metadata and virtual memory transactions."""

import pycircuit as ac

from config import ROUTE_BITS


@ac.struct
class AddTask:
    lhs: ac.u32
    rhs: ac.u32
    dst: ac.u32
    length: ac.u32


@ac.struct
class TaskRequest:
    valid: ac.u1
    opcode: ac.u3
    red_op: ac.u3
    dtype: ac.u3
    route: ac.bits[ROUTE_BITS]
    src_addr: ac.u32
    dst_addr: ac.u32
    row_count: ac.u32
    row_bytes: ac.u32
    src_stride: ac.u32
    dst_stride: ac.u32
    rx_base: ac.u32
    rx_capacity: ac.u32
    local_addr: ac.u32
    expected_bytes: ac.u32
    add: AddTask


@ac.struct
class Flit:
    opcode: ac.u3
    red_op: ac.u3
    dtype: ac.u3
    epoch: ac.u8
    source: ac.u6
    segment: ac.u32
    route: ac.bits[ROUTE_BITS]
    dst_addr: ac.u32
    effective_bytes: ac.u6


@ac.struct
class Ingress:
    valid: ac.u1
    flit: Flit


@ac.struct
class Access:
    valid: ac.u1
    addr: ac.u32
    size: ac.u6
