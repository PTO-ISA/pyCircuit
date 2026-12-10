# ruff: noqa: N802,F841,T201
from typing import Annotated

from pycircuit import log, rule, system


@system
def WrappedValueProbeTop():
    word: Annotated[int, range(256)] = (0 - 1) & 255
    flag: bool = True

    @rule
    def observe_values():
        log("info", "word", word)
        log("info", "flag", flag)
        log("info", "value probe")
