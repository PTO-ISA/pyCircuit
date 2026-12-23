# ruff: noqa: F823, F841, N802
"""Per-PE fetch, synchronization and one-cycle PTO execution."""

import pycircuit as ac


@ac.struct
class Token:
    # ticket indexes the immutable per-PE trace, including all Tile operands.
    opcode: ac.u5
    ticket: ac.u32
    shared: ac.u2  # SharedTileReg read/write flags, no scoreboarding in V1.


@ac.struct
class SyncCommand:
    # 0 idle, 1 SIGNAL, 2 WAIT_FLAG, 3 BARRIER, 4 external completion.
    # PE 0 owns Calendar. 5 post, 6 align, 7 wait. Offset names the round.
    kind: ac.u3
    group: ac.u3
    membership: ac.u8
    offset: ac.u32
    value: ac.u32
    word: ac.u32


@ac.struct
class WordWrite:
    valid: ac.u1
    offset: ac.u32
    value: ac.u32


@ac.struct
class Execution:
    pc: ac.u32
    fetch: ac.u32
    accepted: ac.u1
    halted: ac.u1
    store: WordWrite
    cube: Token
    vec: Token
    lsu: Token


@ac.module
def Pipeline(op: Token, issue: ac.u1) -> Token:
    completed: Token = Token(opcode=0, ticket=0, shared=0)

    @ac.rule
    def execute() -> None:
        completed = op if issue else Token(opcode=0, ticket=0, shared=0)

    return completed


@ac.module
def Cube(op: Token) -> Token:
    return Pipeline(op, 1 if op.opcode == 4 or op.opcode == 5 else 0)


@ac.module
def Vec(op: Token) -> Token:
    return Pipeline(op, 1 if op.opcode >= 6 and op.opcode <= 19 else 0)


@ac.module
def Lsu(op: Token) -> Token:
    return Pipeline(op, 1 if op.opcode >= 1 and op.opcode <= 3 else 0)


@ac.module
def Missing(cmd: SyncCommand) -> ac.u8:
    # One bit per group. An idle or finished member still blocks its peers.
    arrival = ac.four_state("00000001") << cmd.group
    return cmd.membership & ~arrival if cmd.kind == 3 else cmd.membership


@ac.module
def PE(
    op: Token,
    ctrl: SyncCommand,
    dma_kind: ac.u3,
    admitted: ac.u1,
    released: ac.u8,
) -> Execution:
    pc: ac.u32 = 0
    cube = Cube(op)
    vec = Vec(op)
    lsu = Lsu(op)
    mask = ac.four_state("00000001") << ctrl.group
    advance = (
        (op.opcode != 0 and op.opcode <= 19)
        or admitted
        or ctrl.kind == 1
        or (ctrl.kind == 2 and ctrl.word == ctrl.value)
        or (ctrl.kind == 3 and (released & mask) != 0)
        or ctrl.kind == 4
    )
    halted = op.opcode == 0 and dma_kind == 0 and ctrl.kind == 0
    fetch = pc + 1 if advance else pc
    store = WordWrite(
        valid=1 if ctrl.kind == 1 else 0, offset=ctrl.offset, value=ctrl.value
    )

    @ac.rule
    def step() -> None:
        if advance:
            pc = fetch

    return Execution(
        pc=pc,
        fetch=fetch,
        accepted=1 if advance else 0,
        halted=1 if halted else 0,
        store=store,
        cube=cube,
        vec=vec,
        lsu=lsu,
    )
