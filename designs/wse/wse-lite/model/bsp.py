"""One synchronization domain with eight independently configured BSP slots."""

# ruff: noqa: F823, N802 -- captured state and WSE component names.
import pycircuit as ac


@ac.struct
class BspRequest:
    groups: ac.u8
    ready: ac.u8


def slot_bit(slot: ac.u3) -> ac.u8:
    one: ac.u8 = 1
    return one << slot


def combine(a: BspRequest, b: BspRequest) -> BspRequest:
    # A node only blocks a slot it belongs to. A combined request has the
    # same interpretation, so rows can be reduced without adding a cycle.
    return BspRequest(
        groups=a.groups | b.groups,
        ready=(a.ready | ~a.groups) & (b.ready | ~b.groups),
    )


def combine3(a: BspRequest, b: BspRequest, c: BspRequest) -> BspRequest:
    return combine(combine(a, b), c)


def combine8(
    a: BspRequest,
    b: BspRequest,
    c: BspRequest,
    d: BspRequest,
    e: BspRequest,
    f: BspRequest,
    g: BspRequest,
    h: BspRequest,
) -> BspRequest:
    left = combine(combine(a, b), combine(c, d))
    right = combine(combine(e, f), combine(g, h))
    return combine(left, right)


@ac.module
def BspSync(request: BspRequest) -> ac.u8:
    start: ac.u8 = 0

    @ac.rule
    def broadcast() -> None:
        # PCs still point at this round's BSP on the start cycle.
        start = request.groups & request.ready & ~start

    return start
