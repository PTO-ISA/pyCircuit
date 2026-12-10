# ruff: noqa: N802,F841
from typing import Annotated

from pycircuit import report, rule, system


@system
def ReportProbeTop():
    value: Annotated[int, range(256)] = 7

    @rule
    def observe_reports():
        report("first", value)
        report("second", value)
