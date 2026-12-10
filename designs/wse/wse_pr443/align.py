# ruff: noqa: F823, F841, N802
"""Nine-member Calendar domain: arrival barrier, shared time and retirement.

Members report through the nine-bit reports input. Once all bits are recorded,
release remains asserted during the arm/run phases. The common tick starts at
zero on that same alignment edge; data slots start after the eight-cycle arm
window. Retirement waits for all members and an empty network.
"""

import pycircuit as ac


@ac.struct
class DomainStatus:
    phase: ac.u3
    seen: ac.u9
    tick: ac.u16
    release: ac.u1
    retire: ac.u1
    fault: ac.u1


@ac.module
def AlignDomain(
    reports: ac.u9, complete: ac.u9, network_empty: ac.u1, faults: ac.u9
) -> tuple[DomainStatus, ac.u9]:
    phase: ac.u3 = 0
    seen: ac.u9 = 0
    tick: ac.u16 = 0
    failure: ac.u9 = 0
    status = DomainStatus(
        phase=phase,
        seen=seen,
        tick=tick,
        release=1 if phase == 1 or phase == 2 else 0,
        retire=1 if phase == 3 else 0,
        fault=1 if phase == 4 else 0,
    )

    @ac.rule
    def advance() -> None:
        if faults != 0:
            failure = faults
            phase = 4
        elif phase == 0:
            seen = seen | reports
            if seen == 511:
                # The same committed edge establishes the common origin.
                phase = 1
                tick = 0
        elif phase == 1:
            if tick == 7:
                phase = 2
            tick = tick + 1
        elif phase == 2:
            if complete == 511 and network_empty:
                phase = 3
            elif tick == 65535:
                phase = 4
                failure = 511
            else:
                tick = tick + 1
        elif phase == 3:
            # One full acknowledgement phase separates consecutive rounds.
            phase = 0
            seen = 0
            tick = 0

    return status, failure
