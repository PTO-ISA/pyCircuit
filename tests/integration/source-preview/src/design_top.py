# ruff: noqa: N802,F823
from typing import Annotated

from pycircuit import rule, system

from preview.counter import Counter
from preview.types import CounterInput


@system
def DesignTop():
    left_input: Annotated[int, range(256)] = 3
    right_input: Annotated[int, range(256)] = 10
    left_output: Annotated[int, range(256)] = 100
    right_output: Annotated[int, range(256)] = 200
    left = Counter(left_input, left_output, CounterInput(enabled=True))
    right = Counter(right_input, right_output, CounterInput(enabled=True))

    @rule
    def transfer() -> None:
        left_output = left
        right_output = right
