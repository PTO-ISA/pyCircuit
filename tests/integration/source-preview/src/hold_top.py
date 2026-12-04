# ruff: noqa: N802,F841
from typing import Annotated

from pycircuit import system, rule


@system
def HoldTop():
    held: Annotated[int, range(256)] = 7

    @rule
    def observe_without_write():
        assert held == 7
