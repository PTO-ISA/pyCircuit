# ruff: noqa: N802,F823
from typing import Annotated

from pycircuit import log, module, report, rule

from preview.types import CounterInput


@module
def Counter(incoming: Annotated[int, range(256)], outgoing: Annotated[int, range(256)],
            control: CounterInput) -> Annotated[int, range(256)]:
    count: Annotated[int, range(256)] = 0

    @rule(guard=lambda: control.enabled)
    def tick() -> Annotated[int, range(256)]:
        log("info", "counter_tick", outgoing)
        report("count", count)
        previous = count
        count = incoming
        return previous

    return tick
