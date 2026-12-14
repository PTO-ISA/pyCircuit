# ruff: noqa: F841, N802
"""Independent, always-ready, one-cycle read and write ports. No payload RAM."""

import pycircuit as ac

from types import Access


@ac.module
def VirtualMemory(
    read_req: Access, write_req: Access, enabled: ac.u1
) -> tuple[Access, Access, ac.u1, ac.u1]:
    read_done: Access = Access(valid=0, addr=0, size=0)
    write_done: Access = Access(valid=0, addr=0, size=0)

    @ac.rule
    def read_port() -> None:
        if enabled:
            read_done = read_req

    @ac.rule
    def write_port() -> None:
        if enabled:
            write_done = write_req

    return read_done, write_done, enabled, enabled
