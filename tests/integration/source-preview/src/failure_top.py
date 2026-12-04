# ruff: noqa: N802,F841
from typing import Annotated

from pycircuit import log, system, report, rule


@system
def FailureTop():
    count: Annotated[int, range(256)] = 0

    @rule
    def fail_on_second_tick():
        log("info", "failure_probe", count)
        report("last_successful_count", count)
        assert count == 0, "the second registered tick violates the invariant"
        count = 1
