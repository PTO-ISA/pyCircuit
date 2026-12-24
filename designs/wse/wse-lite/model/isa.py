"""WSE instructions and SRAM addressing for the programmable mesh."""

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
BSP = 12


@ac.struct
class Instruction:
    op: ac.u4
    reg: ac.u3
    imm: ac.bits[128]
    x: ac.u3
    y: ac.u3
    addr: ac.u27
    length: ac.u11
    counter: ac.u2
    spr: ac.u2
    mask: ac.u4
    target: ac.u5
    latency: ac.u8 = 1
    from_sram: ac.u1
    src: ac.u27
    slot: ac.u3


@ac.struct
class ProgramWord:
    loading: ac.u1
    address: ac.u5
    instruction: Instruction
    groups: ac.u8


def bit_offset(offset: ac.u11) -> ac.u14:
    wide: ac.u14 = offset
    return wide << 3


def row_space(offset: ac.u10) -> ac.u11:
    size: ac.u11 = 1024
    used: ac.u11 = offset
    return size - used
