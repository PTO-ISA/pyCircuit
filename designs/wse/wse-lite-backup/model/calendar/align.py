# ruff: noqa: F823, F841, N802
"""One launch at a time. The installed opcode selects the alignment domain."""

import pycircuit as ac
from config import MIN_ARM, NODES


@ac.struct
class Schedule:
    members: ac.bits[NODES]
    arm: ac.u32
    deadline: ac.u32


@ac.struct
class Window:
    start: ac.u32
    duration: ac.u32
    source: ac.u6
    ports: ac.u5


@ac.struct
class CalendarCommand:
    # 1 write local window, 2 seal opcode image, 3 launch, 4 unlock a retired image.
    kind: ac.u3
    opcode: ac.u3
    node: ac.u6
    index: ac.u6
    window: Window
    schedule: Schedule


@ac.struct
class DomainStatus:
    sequence: ac.u32
    phase: ac.u3
    seen: ac.bits[NODES]
    tick: ac.u32
    release: ac.u1
    retire: ac.u1
    fault: ac.u1
    opcode: ac.u3
    members: ac.bits[NODES]


@ac.module
def AlignDomain(
    command: CalendarCommand,
    reports: ac.bits[NODES],
    complete: ac.bits[NODES],
    comm_done: ac.bits[NODES],
    network_empty: ac.u1,
    faults: ac.bits[NODES],
) -> tuple[DomainStatus, ac.bits[NODES], ac.u1, ac.u1]:
    sequence: ac.u32 = 0
    phase: ac.u3 = 0
    seen: ac.bits[NODES] = 0
    tick: ac.u32 = 0
    failure: ac.bits[NODES] = 0
    opcode: ac.u3 = 0
    locked: ac.u1 = 0
    schedules: ac.table[8, Schedule] = 0
    # Include cores doing local PTO work alongside the scheduled transfers.
    compute_members: ac.bits[NODES] = 0
    active = schedules[opcode]
    members = active.members | compute_members
    loaded: ac.u8 = 0
    select = ac.four_state("00000001") << command.opcode
    installed = (loaded & select) != 0
    image = command.schedule
    invalid = (
        phase != 0
        or opcode != 0
        or not network_empty
        or command.opcode == 0
        or (command.opcode == 7 and (command.kind != 3 or image.members == 0))
        or (
            command.kind == 1
            and (
                command.node >= NODES
                or command.window.source >= NODES
                or (command.window.ports == 0 and command.window.start != 0)
                or (command.window.start != 0 and command.window.start < MIN_ARM)
                or (command.window.start != 0 and command.window.duration == 0)
            )
        )
        or (command.kind != 3 and (locked or installed))
        or (command.kind == 3 and command.opcode != 7 and not installed)
        or (
            command.kind == 2
            and (
                image.members == 0 or image.arm < MIN_ARM or image.deadline <= image.arm
            )
        )
    )
    bad_command = (
        (phase != 0 or opcode != 0 or not network_empty)
        if command.kind == 4
        else (command.kind != 0 and invalid)
    )
    write = command.kind == 1 and not invalid
    # Opcode 7 launches a local-only round with no installed windows.
    expired = (
        phase == 2
        and opcode != 7
        and tick >= active.deadline
        and ((comm_done & active.members) != active.members or not network_empty)
    )
    status = DomainStatus(
        sequence=sequence,
        phase=phase,
        seen=seen,
        tick=tick,
        release=1 if phase == 1 or phase == 2 else 0,
        retire=1 if phase == 3 else 0,
        fault=1 if phase == 4 else 0,
        opcode=opcode,
        members=members,
    )

    @ac.rule
    def advance() -> None:
        if faults != 0:
            failure = faults
            phase = 4
        elif phase == 0:
            if command.kind == 4:
                loaded = 0
                locked = 0
            elif command.kind == 2:
                loaded = loaded | select
                schedules[command.opcode] = image
            elif command.kind == 3:
                sequence = sequence + 1
                opcode = command.opcode
                compute_members = command.schedule.members
                locked = 1
            elif opcode != 0:
                seen = seen | reports
                if seen == members:
                    phase = 1
                    tick = 0
        elif phase == 1:
            tick = tick + 1
            if opcode == 7 or tick == active.arm:
                phase = 2
        elif phase == 2:
            if complete == members and network_empty:
                phase = 3
            else:
                tick = tick + 1
        elif phase == 3:
            phase = 0
            seen = 0
            tick = 0
            opcode = 0
            compute_members = 0

    return status, failure, 1 if write else 0, 1 if bad_command or expired else 0
