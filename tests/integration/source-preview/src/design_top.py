# ruff: noqa: N802,F823
from typing import Annotated

from preview.counter import Counter
from preview.types import CounterInput
from pycircuit import rule, system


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
        left_output = left  # noqa: F841 -- Rule writes module state.
        right_output = right  # noqa: F841 -- Rule writes module state.
