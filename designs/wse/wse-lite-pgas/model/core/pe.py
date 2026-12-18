# ruff: noqa: N802
"""One PTO issue per PE per cycle. Each engine returns its own tag one cycle later."""

import pycircuit as ac


@ac.struct
class Token:
    # ticket indexes the immutable per-PE trace, including all Tile operands.
    opcode: ac.u5
    ticket: ac.u32
    shared: ac.u2  # SharedTileReg read/write flags, no scoreboarding in V1.


@ac.struct
class Execution:
    accepted: ac.u1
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
def PE(op: Token) -> Execution:
    cube = Cube(op)
    vec = Vec(op)
    lsu = Lsu(op)
    return Execution(
        accepted=1 if op.opcode != 0 and op.opcode <= 19 else 0,
        cube=cube,
        vec=vec,
        lsu=lsu,
    )
