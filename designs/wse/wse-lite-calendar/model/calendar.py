# ruff: noqa: F823, F841, N802
"""Local reservation windows and per-round cursor."""

import pycircuit as ac

from align import CalendarCommand, DomainStatus, Window


@ac.module
def CalReg(
    command: CalendarCommand, write: ac.u1, own_id: ac.u6, domain: DomainStatus
) -> tuple[Window, ac.u1]:
    # A zero start terminates the installed stream for this opcode.
    windows: ac.table[512, Window] = 0
    cursor: ac.u6 = 0
    window = windows[ac.concat(domain.opcode, cursor)]
    start = window.start
    delta = domain.tick - start
    active = (
        domain.phase == 2
        and start != 0
        and domain.tick >= start
        and delta < window.duration
    )

    @ac.rule
    def load() -> None:
        if write and command.node == own_id:
            windows[ac.concat(command.opcode, command.index)] = command.window

    @ac.rule
    def advance() -> None:
        if domain.retire:
            cursor = 0
        elif active and delta == window.duration - 1 and cursor != 63:
            cursor = cursor + 1

    return window, 1 if active else 0
