"""Single-node WSE-Lite. One producer and one consumer share a local SRAM."""

# ruff: noqa: F823, N802 -- captured state and WSE instruction names.
import pycircuit as ac


@ac.struct
class Tile:
    dst: ac.u19
    data: ac.bits[128]
    length: ac.u5
    counter: ac.u2


@ac.struct
class Subscription:
    active: ac.u1
    counter: ac.u2
    target: ac.u32


def reached(slot: Subscription, counts: ac.table[4, ac.u32]) -> ac.u1:
    return slot.active & (counts[slot.counter] >= slot.target)


# ndf: implements=WSE-SPEC-001,WSE-SPEC-002
@ac.module
def Node():
    sram = ac.sync_mem[ac.u32](depth=131072)
    writes = ac.queue[Tile](depth=2, ready_policy="local_occupancy")
    tile: Tile = Tile()
    counts: ac.table[4, ac.u32] = 0
    slots: ac.table[4, Subscription] = Subscription()

    @ac.method
    def WriteNotify(dst: ac.u19, y: ac.bits[128], length: ac.u5, notify: ac.u2) -> None:
        assert dst[0:2] == 0, "unaligned Tile"
        assert (length > 0) & (length <= 16), "invalid Tile length"
        end: ac.u20 = dst
        size: ac.u20 = length
        end = end + size
        assert end <= 524288, "Tile exceeds SRAM"
        writes.push(Tile(dst=dst, data=y, length=length, counter=notify))

    # SHA commits the final word and the completion in the same transaction.
    @ac.rule
    def writeback() -> None:
        if tile.length == 0:
            tile = writes.pop()
        mask: ac.u4 = 15
        if tile.length == 1:
            mask = 1
        elif tile.length == 2:
            mask = 3
        elif tile.length == 3:
            mask = 7
        sram.write(tile.dst[2:19], tile.data[0:32], mask=mask)
        if tile.length > 4:
            tile.dst = tile.dst + 4
            tile.data = tile.data >> 32
            tile.length = tile.length - 4
        else:
            c = tile.counter
            assert counts[c] != 0xFFFFFFFF, "counter overflow"
            counts[c] = counts[c] + 1
            tile.length = 0

    # Monotonic counts keep a reached SPR ready until the consumer takes it.
    ready = ac.concat(
        reached(slots[3], counts),
        reached(slots[2], counts),
        reached(slots[1], counts),
        reached(slots[0], counts),
    )

    @ac.method
    def Subscribe(C: ac.u2, expval: ac.u32, notify: ac.u2) -> None:
        assert slots[notify].active == 0, "SPR in use"
        for i in range(4):
            assert ~(slots[i].active & ~ready[i] & (slots[i].counter == C)), "C armed"
        slots[notify] = Subscription(active=1, counter=C, target=expval)

    @ac.method(guard=lambda spr: ready[spr])
    def Wait(spr: ac.u2) -> None:
        slots[spr].active = 0

    @ac.method(guard=lambda mask: (ready & mask) != 0)
    def WaitAny(mask: ac.u4) -> ac.u2:
        winner, valid = ac.priority_encode(ready & mask, order="low")
        slots[winner].active = 0
        return winner

    @ac.method
    def ReadRequest(addr: ac.u19) -> None:
        assert addr[0:2] == 0, "unaligned read"
        sram.request(addr[2:19])

    @ac.method
    def ReadResult() -> ac.u32:
        return sram.result()
