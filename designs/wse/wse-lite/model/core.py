"""In-order WSE core with a local instruction memory and a shared SRAM read port."""

# ruff: noqa: F823, N802 -- captured state and WSE instruction names.
import pycircuit as ac
from wse.model.bsp import BspRequest, slot_bit
from wse.model.isa import (
    ADD,
    BNE,
    BSP,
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
    ProgramWord,
    bit_offset,
    row_space,
)
from wse.model.router import LocalFIFO, Tile
from wse.model.sha import SHA, SubscribeRequest, Subscription
from wse.model.sram import LocalSRAM, Store
from wse.model.ssa import SSA


@ac.struct
class CoreState:
    pc: ac.u5
    halted: ac.u1
    regs: ac.table[8, ac.bits[128]]


@ac.module
def Core(
    program: ProgramWord,
    tx: LocalFIFO,
    sha: SHA,
    sram: LocalSRAM,
    ssa: SSA,
    bsp_start: ac.u8,
) -> tuple[CoreState, Store, SubscribeRequest, BspRequest]:
    # Instruction memory. The host loads one instruction per cycle before execution.
    code: ac.table[32, Instruction] = 0
    groups: ac.u8 = 0

    @ac.rule(guard=lambda: program.loading)
    def load_program() -> None:
        code[program.address] = program.instruction
        groups = program.groups

    # Core fetch and register file. The PC selects the instruction until it retires.
    pc: ac.u5 = 0
    regs: ac.table[8, ac.bits[128]] = 0
    elapsed: ac.u8 = 0
    inst = code[pc]
    value = regs[inst.reg]
    # A blocked BSP keeps the same arrival asserted until its slot starts.
    arrival = slot_bit(inst.slot) if ~program.loading & (inst.op == BSP) else 0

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

    # A blocked wait keeps the PC on the same instruction.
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
            already_ready = sha.Subscribe()
            ssa.Reserve(inst.spr, already_ready)
        elif (op == WAIT) | (op == WAIT_ANY):
            one: ac.u4 = 1
            mask = inst.mask if op == WAIT_ANY else one << inst.spr
            winner, valid = ac.priority_encode(ssa.Ready() & mask, order="low")
            if valid:
                ssa.Consume(winner)
                if op == WAIT_ANY:
                    result: ac.bits[128] = winner
                    regs[inst.reg] = result
            else:
                next_pc = pc
        elif op == BSP:
            assert (arrival & groups) != 0, "not a member of this BSP group"
            if (arrival & bsp_start) == 0:
                next_pc = pc
        elif op == WRITE_NOTIFY:
            done = WriteNotify()
            if ~done:
                next_pc = pc
        elif (op == JMP) | ((op == BNE) & (value != inst.imm)):
            next_pc = inst.target
        pc = next_pc

    state = CoreState(pc=pc, halted=~program.loading & (inst.op == HALT), regs=regs)
    store = Store(enabled=inst.op == STORE, addr=inst.addr, data=value[0:32])
    sub = SubscribeRequest(
        enabled=inst.op == SUBSCRIBE,
        counter=inst.counter,
        slot=Subscription(target=value[0:32], spr=inst.spr),
    )
    return state, store, sub, BspRequest(groups=groups, ready=arrival)
