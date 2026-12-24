"""Track subscriptions and consume ready SPRs using committed SHA counts."""

# ruff: noqa: N802 -- WSE module and instruction names.
import pycircuit as ac


@ac.struct
class Subscription:
    active: ac.u1
    counter: ac.u2
    target: ac.u32


def reached(slot: Subscription, counts: ac.table[4, ac.u32]) -> ac.u1:
    return slot.active & (counts[slot.counter] >= slot.target)


@ac.module
def SSA(counts: ac.table[4, ac.u32]):
    # Each SPR indexes one subscription until Wait or WaitAny consumes it.
    slots: ac.table[4, Subscription] = Subscription()
    ready = ac.concat(
        reached(slots[3], counts),
        reached(slots[2], counts),
        reached(slots[1], counts),
        reached(slots[0], counts),
    )

    @ac.method
    def Subscribe(C: ac.u2, expval: ac.u32, notify: ac.u2) -> None:
        assert slots[notify].active == 0, "SPR in use"
        armed: ac.u1 = 0
        for i in range(4):
            armed = armed | (slots[i].active & ~ready[i] & (slots[i].counter == C))
        assert ~armed, "C armed"
        slots[notify] = Subscription(active=1, counter=C, target=expval)

    @ac.method(guard=lambda spr: ready[spr])
    def Wait(spr: ac.u2) -> None:
        slots[spr] = Subscription()

    @ac.method(guard=lambda mask: (ready & mask) != 0)
    def WaitAny(mask: ac.u4) -> ac.u2:
        winner, valid = ac.priority_encode(ready & mask, order="low")
        slots[winner] = Subscription()
        return winner
