"""WSE instruction format and two example ROM images."""

import pycircuit as ac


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
    x: ac.u1
    y: ac.u1
    addr: ac.u19
    length: ac.u5
    counter: ac.u2
    spr: ac.u2
    mask: ac.u4
    target: ac.u5
    latency: ac.u8 = 1


def producer(pc: ac.u5) -> Instruction:
    match pc:
        case 0:
            inst = Instruction(op=MOV, reg=0, imm=0xAABBCCDD)
        case 1:
            inst = Instruction(
                op=WRITE_NOTIFY, x=1, y=1, reg=0, addr=4, length=4, counter=0
            )
        case 2:
            inst = Instruction(op=MOV, reg=1, imm=0xDEADBEEF000000000000FFEE00000000)
        case 3:
            inst = Instruction(op=MOV, reg=2, imm=1)
        # Each round sends two Tiles and waits for the peer to finish reading.
        case 4:
            inst = Instruction(op=ADD, reg=1, imm=1, latency=3)
        case 5:
            inst = Instruction(
                op=WRITE_NOTIFY, x=1, y=1, reg=1, addr=0, length=6, counter=1
            )
        case 6:
            inst = Instruction(
                op=WRITE_NOTIFY, x=1, y=1, reg=1, addr=8, length=16, counter=1
            )
        case 7:
            inst = Instruction(op=SUBSCRIBE, reg=2, counter=2, spr=0)
        case 8:
            inst = Instruction(op=WAIT_ANY, reg=5, mask=1)
        case 9:
            inst = Instruction(op=LOAD, reg=3, addr=524284)
        case 10:
            inst = Instruction(op=MUL, reg=3, imm=2, latency=2)
        case 11:
            inst = Instruction(op=ADD, reg=2, imm=1)
        case 12:
            inst = Instruction(op=BNE, reg=2, imm=3, target=4)
        case 13:
            inst = Instruction(op=STORE, reg=3, addr=0)
        case 14:
            inst = Instruction(op=LOAD, reg=4, addr=0)
        case _:
            inst = Instruction(op=HALT)
    return inst


def consumer(pc: ac.u5) -> Instruction:
    match pc:
        case 0:
            inst = Instruction(op=MOV, reg=0, imm=2)
        case 1:
            inst = Instruction(op=SUBSCRIBE, reg=0, counter=1, spr=3)
        case 2:
            inst = Instruction(op=WAIT, spr=3)
        case 3:
            inst = Instruction(op=LOAD, reg=1, addr=0)
        case 4:
            inst = Instruction(op=LOAD, reg=2, addr=4)
        case 5:
            inst = Instruction(op=LOAD, reg=3, addr=20)
        case 6:
            inst = Instruction(op=ADD, reg=1, imm=100, latency=3)
        case 7:
            inst = Instruction(
                op=WRITE_NOTIFY, x=0, y=0, reg=1, addr=524284, length=4, counter=2
            )
        case 8:
            inst = Instruction(op=ADD, reg=0, imm=2)
        case 9:
            inst = Instruction(op=BNE, reg=0, imm=6, target=1)
        # Late subscriptions. The first mask excludes SPR 0.
        case 10:
            inst = Instruction(op=MOV, reg=4, imm=1)
        case 11:
            inst = Instruction(op=SUBSCRIBE, reg=4, counter=0, spr=2)
        case 12:
            inst = Instruction(op=SUBSCRIBE, reg=4, counter=1, spr=0)
        case 13:
            inst = Instruction(op=SUBSCRIBE, reg=4, counter=1, spr=1)
        case 14:
            inst = Instruction(op=WAIT_ANY, reg=5, mask=0b0110)
        case 15:
            inst = Instruction(op=WAIT_ANY, reg=6, mask=0b0101)
        case 16:
            inst = Instruction(op=WAIT_ANY, reg=7, mask=0b0100)
        case _:
            inst = Instruction(op=HALT)
    return inst


def fetch(image: ac.u1, pc: ac.u5) -> Instruction:
    return consumer(pc) if image else producer(pc)
