# ruff: noqa: N802,F841
from typing import Annotated

from pycircuit import system, report, rule


@system
def DuplicateReportTop():
    value: Annotated[int, range(256)] = 7

    @rule
    def observe_duplicate_report():
        report("same", value)
        report("same", value)
