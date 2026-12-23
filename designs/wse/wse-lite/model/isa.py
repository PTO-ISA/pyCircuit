"""WSE opcodes, instruction layout for the programmable mesh."""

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
