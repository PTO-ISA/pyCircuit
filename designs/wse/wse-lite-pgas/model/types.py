"""Descriptor, wire metadata and virtual memory transactions."""

import pycircuit as ac


@ac.struct
class DmaRow:
    # Kind 0 is idle, 1 is GET and 2 is PUT.
    kind: ac.u2
    peer: ac.u6
    local_addr: ac.u32
    remote_addr: ac.u32
    length: ac.u32
    slot: ac.u3


@ac.struct
class Access:
    valid: ac.u1
    addr: ac.u32
    size: ac.u6
