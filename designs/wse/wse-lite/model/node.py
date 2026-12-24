"""WSE node with an in-order Core, SHA writeback and SSA subscriptions.

These three functions share one Node module. The XY Router and its local
FIFOs are child modules. See the node diagram in docs/spec.md.
"""

# ruff: noqa: F823, N802 -- captured state and WSE instruction names.
import pycircuit as ac
from wse.model.isa import (
    ADD,
    BNE,
    HALT,
    JMP,
    LOAD,
    MOV,
    MUL,
    SRAM_BYTES,
    STORE,
    SUBSCRIBE,
    WAIT,
    WAIT_ANY,
    WRITE_NOTIFY,
    Instruction,
)
from wse.model.router import Link, LocalFIFO, Router, Tile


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


@ac.struct
class Subscription:
    active: ac.u1
    counter: ac.u2
    target: ac.u32


def reached(slot: Subscription, counts: ac.table[4, ac.u32]) -> ac.u1:
    return slot.active & (counts[slot.counter] >= slot.target)


def bit_offset(offset: ac.u11) -> ac.u14:
    wide: ac.u14 = offset
    return wide << 3


def row_space(offset: ac.u10) -> ac.u11:
    size: ac.u11 = 1024
    used: ac.u11 = offset
    return size - used


# ndf: implements=WSE-SPEC-001,WSE-SPEC-002,WSE-SPEC-003,WSE-SPEC-006
@ac.module
def Node(
    program: ProgramWord,
    x: ac.u2,
    y: ac.u2,
    north_in: Link,
    north_out: Link,
    south_in: Link,
    south_out: Link,
    east_in: Link,
    east_out: Link,
    west_in: Link,
    west_out: Link,
) -> NodeState:
    # Mesh interface. The Router can forward Tiles while the Core waits or halts.
    tx = LocalFIFO()
    rx = LocalFIFO()
    Router(
        program.loading,
        x,
        y,
        tx,
        rx,
        north_in,
        north_out,
        south_in,
        south_out,
        east_in,
        east_out,
        west_in,
        west_out,
    )

    # Instruction memory. The host loads one instruction per cycle before execution.
    code: ac.table[32, Instruction] = 0

    @ac.rule(guard=lambda: program.loading)
    def load_program() -> None:
        code[program.address] = program.instruction

    # Core fetch and register file. The PC selects the instruction until it retires.
    pc: ac.u5 = 0
    regs: ac.table[8, ac.bits[128]] = 0
    elapsed: ac.u8 = 0
    inst = code[pc]
    value = regs[inst.reg]

    # Shared SRAM. LOAD and WriteNotify share the read port. STORE and SHA
    # share the write port. Each access addresses one 1024-byte row.
    sram = ac.sync_mem[ac.bits[8192]](depth=SRAM_BYTES >> 10)

    # WriteNotify. Keep the SRAM snapshot across TX stalls. A register source
    # can go straight to the TX FIFO. Enqueue completes the local instruction.
    payload: ac.bits[8192] = 0

    @ac.method
    def WriteNotify() -> ac.u1:
        src = inst.src
        dst = inst.addr
        length = inst.length
        assert (length > 0) & (length <= 1024), "invalid Tile length"
        assert dst[0:2] == 0, "unaligned Tile destination"
        space = row_space(src[0:10])
        done: ac.u1 = 0
        if inst.from_sram & (elapsed == 0):
            assert src[0:2] == 0, "unaligned Tile source"
            sram.request(src[10:27])
            elapsed = 1
        elif inst.from_sram & (elapsed == 1):
            payload = sram.result() >> bit_offset(src[0:10])
            elapsed = 3
            if length > space:
                sram.request(src[10:27] + 1)
                elapsed = 2
        elif inst.from_sram & (elapsed == 2):
            payload = payload | (sram.result() << bit_offset(space))
            elapsed = 3
        else:
            data: ac.bits[8192] = value
            if inst.from_sram:
                data = payload
            else:
                assert length <= 16, "Tile exceeds register"
            tx.send(
                Tile(
                    x=inst.x,
                    y=inst.y,
                    dst=dst,
                    data=data,
                    length=length,
                    counter=inst.counter,
                )
            )
            elapsed = 0
            done = 1
        return done

    # SHA receive and writeback. Keep the uncommitted tail of a cross-row Tile.
    # STORE takes the write port for one cycle without advancing the RX FIFO or tail.
    tile: Tile = Tile(x=0, y=0, dst=0, data=0, length=0, counter=0)
    counts: ac.table[4, ac.u32] = 0

    @ac.rule(guard=lambda: ~program.loading)
    def writeback() -> None:
        if inst.op == STORE:
            word: ac.bits[8192] = value[0:32]
            lanes: ac.bits[1024] = 15
            offset = inst.addr[0:10]
            sram.write(
                inst.addr[10:27], word << bit_offset(offset), mask=lanes << offset
            )
        else:
            if tile.length == 0:
                tile = rx.receive()
            start = tile.dst[0:10]
            space = row_space(start)
            one: ac.bits[1024] = 1
            mask = ((one << tile.length) - 1) << start
            sram.write(tile.dst[10:27], tile.data << bit_offset(start), mask=mask)
            if tile.length > space:
                advance: ac.u27 = space
                tile.dst = tile.dst + advance
                tile.data = tile.data >> bit_offset(space)
                tile.length = tile.length - space
            else:
                # The last row and its completion count commit together.
                c = tile.counter
                assert counts[c] != 0xFFFFFFFF, "counter overflow"
                counts[c] = counts[c] + 1
                tile.length = 0

    # SSA subscriptions. Each SPR indexes one slot. Readiness follows the
    # committed SHA counts until Wait or WaitAny consumes the subscription.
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

    # Core execution. A blocked wait holds this Rule while SHA can still write back.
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
                sram.request(inst.addr[10:27])
                elapsed = 1
                next_pc = pc
            else:
                row = sram.result() >> bit_offset(inst.addr[0:10])
                loaded: ac.bits[128] = row[0:32]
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
            done = WriteNotify()
            if ~done:
                next_pc = pc
        elif (op == JMP) | ((op == BNE) & (value != inst.imm)):
            next_pc = inst.target
        pc = next_pc

    return NodeState(
        pc=pc, halted=~program.loading & (inst.op == HALT), regs=regs, counts=counts
    )
