"""WSE opcodes, instruction layout and constructors for fixed workloads."""

import pycircuit as ac


SRAM_BYTES = 104_857_600  # 100 MiB

HALT = 0
MOV = 1
ADD = 2
MUL = 3
LOAD = 4
STORE = 5
SUBSCRIBE = 6
WAIT = 7
WAIT_ANY = 8
WRITE_NOTIFY = 9
BNE = 10
JMP = 11


@ac.struct
class Instruction:
    op: ac.u4
    reg: ac.u3
    imm: ac.bits[128]
    x: ac.u2
    y: ac.u2
    addr: ac.u27
    length: ac.u11
    counter: ac.u2
    spr: ac.u2
    mask: ac.u4
    target: ac.u5
    latency: ac.u8 = 1
    from_sram: ac.u1
    src: ac.u27


def mov(reg: ac.u3, imm: ac.bits[128]) -> Instruction:
    return Instruction(op=MOV, reg=reg, imm=imm)


def add(reg: ac.u3, imm: ac.bits[128], latency: ac.u8) -> Instruction:
    return Instruction(op=ADD, reg=reg, imm=imm, latency=latency)


def mul(reg: ac.u3, imm: ac.bits[128], latency: ac.u8) -> Instruction:
    return Instruction(op=MUL, reg=reg, imm=imm, latency=latency)


def load(reg: ac.u3, addr: ac.u27) -> Instruction:
    return Instruction(op=LOAD, reg=reg, addr=addr)


def store(reg: ac.u3, addr: ac.u27) -> Instruction:
    return Instruction(op=STORE, reg=reg, addr=addr)


def subscribe(counter: ac.u2, reg: ac.u3, spr: ac.u2) -> Instruction:
    return Instruction(op=SUBSCRIBE, counter=counter, reg=reg, spr=spr)


def wait(spr: ac.u2) -> Instruction:
    return Instruction(op=WAIT, spr=spr)


def wait_any(reg: ac.u3, mask: ac.u4) -> Instruction:
    return Instruction(op=WAIT_ANY, reg=reg, mask=mask)


def write_notify(
    x: ac.u2, y: ac.u2, reg: ac.u3, addr: ac.u27, length: ac.u11, counter: ac.u2
) -> Instruction:
    return Instruction(
        op=WRITE_NOTIFY, x=x, y=y, reg=reg, addr=addr, length=length, counter=counter
    )


def bne(reg: ac.u3, imm: ac.bits[128], target: ac.u5) -> Instruction:
    return Instruction(op=BNE, reg=reg, imm=imm, target=target)


def halt() -> Instruction:
    return Instruction(op=HALT)
