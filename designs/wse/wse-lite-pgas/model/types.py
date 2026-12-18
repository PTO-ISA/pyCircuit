"""Descriptor, wire metadata and virtual memory transactions."""

import pycircuit as ac


@ac.struct
class AddTask:
    lhs: ac.u32
    rhs: ac.u32
    dst: ac.u32
    length: ac.u32


@ac.struct
class Instruction:
    # One Core port issues a DMA row or an ADD. Kind 0 denotes an idle port.
    kind: ac.u2
    peer: ac.u6
    local_addr: ac.u32
    remote_addr: ac.u32
    length: ac.u32
    slot: ac.u3
    add: AddTask


@ac.struct
class Access:
    valid: ac.u1
    addr: ac.u32
    size: ac.u6
