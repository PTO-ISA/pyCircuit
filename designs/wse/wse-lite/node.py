"""Autonomous in-order WSE node with a point-to-point Tile link."""

# ruff: noqa: F823, N802 -- captured state and WSE instruction names.
import pycircuit as ac
from wse.kernel import (
    ADD,
    BNE,
    HALT,
    JMP,
    LOAD,
    MOV,
    MUL,
    STORE,
    SUBSCRIBE,
    WAIT,
    WAIT_ANY,
    WRITE_NOTIFY,
    Instruction,
)


@ac.struct
class Tile:
    dst: ac.u19
    data: ac.bits[128]
    length: ac.u5
    counter: ac.u2


@ac.module
def Link():
    fifo = ac.queue[Tile](depth=2, ready_policy="local_occupancy")

    @ac.method
    def send(packet: Tile) -> None:
        fifo.push(packet)

    @ac.method
    def receive() -> Tile:
        return fifo.pop()


@ac.struct
class Subscription:
    active: ac.u1
    counter: ac.u2
    target: ac.u32


def reached(slot: Subscription, counts: ac.table[4, ac.u32]) -> ac.u1:
    return slot.active & (counts[slot.counter] >= slot.target)


@ac.struct
class ProgramWord:
    loading: ac.u1
    address: ac.u5
    instruction: Instruction


@ac.struct
class NodeState:
    pc: ac.u5
    halted: ac.u1
    regs: ac.table[8, ac.bits[128]]
    counts: ac.table[4, ac.u32]


# ndf: implements=WSE-SPEC-001,WSE-SPEC-002,WSE-SPEC-003,WSE-SPEC-006
@ac.module
def Node(program: ProgramWord, tx: Link, rx: Link) -> NodeState:
    code: ac.table[32, Instruction] = 0
    pc: ac.u5 = 0
    regs: ac.table[8, ac.bits[128]] = 0
    elapsed: ac.u8 = 0
    inst = code[pc]
    value = regs[inst.reg]

    sram = ac.sync_mem[ac.u32](depth=131072)
    sends = ac.queue[Tile](depth=2, ready_policy="local_occupancy")
    tile: Tile = Tile()
    counts: ac.table[4, ac.u32] = 0
    slots: ac.table[4, Subscription] = Subscription()

    @ac.rule(guard=lambda: program.loading)
    def load_program() -> None:
        code[program.address] = program.instruction

    @ac.method
    def WriteNotify(dst: ac.u19, y: ac.bits[128], length: ac.u5, notify: ac.u2) -> None:
        assert dst[0:2] == 0, "unaligned Tile"
        assert (length > 0) & (length <= 16), "invalid Tile length"
        end: ac.u20 = dst
        size: ac.u20 = length
        end = end + size
        assert end <= 524288, "Tile exceeds SRAM"
        sends.push(Tile(dst=dst, data=y, length=length, counter=notify))

    @ac.rule
    def transmit() -> None:
        tx.send(sends.pop())

    # Core stores take the single write port. Otherwise SHA drains one word.
    @ac.rule(guard=lambda: ~program.loading)
    def writeback() -> None:
        if inst.op == STORE:
            sram.write(inst.addr[2:19], value[0:32])
        else:
            if tile.length == 0:
                tile = rx.receive()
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

    @ac.rule(guard=lambda: ~program.loading & (inst.op != HALT))
    def execute() -> None:
        op = inst.op
        next_pc = pc + 1
        if op == MOV:
            regs[inst.reg] = inst.imm
        elif (op == ADD) | (op == MUL):
            assert inst.latency > 0
            elapsed = elapsed + 1
            if elapsed < inst.latency:
                next_pc = pc
            else:
                elapsed = 0
                regs[inst.reg] = value + inst.imm if op == ADD else value * inst.imm
        elif op == LOAD:
            assert inst.addr[0:2] == 0
            if elapsed == 0:
                sram.request(inst.addr[2:19])
                elapsed = 1
                next_pc = pc
            else:
                loaded: ac.bits[128] = sram.result()
                regs[inst.reg] = loaded
                elapsed = 0
        elif op == STORE:
            assert inst.addr[0:2] == 0
        elif op == SUBSCRIBE:
            Subscribe(inst.counter, value[0:32], inst.spr)
        elif op == WAIT:
            Wait(inst.spr)
        elif op == WAIT_ANY:
            winner: ac.bits[128] = WaitAny(inst.mask)
            regs[inst.reg] = winner
        elif op == WRITE_NOTIFY:
            WriteNotify(inst.addr, value, inst.length, inst.counter)
        elif (op == JMP) | ((op == BNE) & (value != inst.imm)):
            next_pc = inst.target
        pc = next_pc

    return NodeState(
        pc=pc, halted=~program.loading & (inst.op == HALT), regs=regs, counts=counts
    )


@ac.module
def Pair(a: ProgramWord, b: ProgramWord) -> tuple[NodeState, NodeState]:
    forward = Link()
    reverse = Link()
    sender = Node(a, forward, reverse)
    receiver = Node(b, reverse, forward)
    return sender, receiver
