# ruff: noqa: F841, N802
"""Independent, always-ready, one-cycle virtual ports. No payload RAM."""

import pycircuit as ac

from types import Access


@ac.module
def MemoryPort(request: Access, enabled: ac.u1) -> Access:
    response: Access = Access(valid=0, addr=0, size=0)

    @ac.rule
    def access() -> None:
        if enabled:
            response = request

    return response


@ac.module
def VirtualMemory(
    read_req: Access, write_req: Access, enabled: ac.u1
) -> tuple[Access, Access, ac.u1, ac.u1]:
    read_done = MemoryPort(read_req, enabled)
    write_done = MemoryPort(write_req, enabled)
    return read_done, write_done, enabled, enabled
