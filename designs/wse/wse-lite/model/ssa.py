"""Sync Subscribe Agent managing four local SPR completion events."""

# ruff: noqa: F823, N802 -- captured state and WSE module name.
import pycircuit as ac


@ac.module
def SSA():
    reserved: ac.u4 = 0
    requested: ac.u4 = 0
    completed: ac.u4 = 0
    one: ac.u4 = 1

    # One outstanding request per SPR makes a single phase bit sufficient.
    # Core advances the request phase only if it needs a future notification.
    @ac.method
    def Reserve(index: ac.u2, already_ready: ac.u1) -> None:
        assert ~reserved[index], "SPR in use"
        bit = one << index
        reserved = reserved | bit
        if ~already_ready:
            requested = requested ^ bit

    @ac.method
    def Notify(index: ac.u2) -> None:
        completed = completed ^ (one << index)

    @ac.method
    def Ready() -> ac.u4:
        return reserved & ~(requested ^ completed)

    @ac.method
    def Consume(index: ac.u2) -> None:
        reserved = reserved & ~(one << index)
