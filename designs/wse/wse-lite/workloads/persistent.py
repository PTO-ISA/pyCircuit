"""Two rounds of data transfer and computed replies between nodes 0 and 8."""

import pycircuit as ac
from wse.model.isa import (
    SRAM_BYTES,
    Instruction,
    add,
    bne,
    halt,
    load,
    mov,
    mul,
    store,
    subscribe,
    wait,
    wait_any,
    write_notify,
)


def producer(pc: ac.u5) -> Instruction:
    match pc:
        case 0:
            inst = mov(0, 0xAABBCCDD)
        case 1:
            inst = write_notify(2, 2, 0, 4, 4, 0)
        case 2:
            inst = mov(1, 0xDEADBEEF000000000000FFEE00000000)
        case 3:
            inst = mov(2, 1)
        # Each round sends two Tiles and waits for the peer to finish reading.
        case 4:
            inst = add(1, 1, 3)
        case 5:
            inst = write_notify(2, 2, 1, 0, 6, 1)
        case 6:
            inst = write_notify(2, 2, 1, 8, 16, 1)
        case 7:
            inst = subscribe(2, 2, 0)
        case 8:
            inst = wait_any(5, 1)
        case 9:
            inst = load(3, SRAM_BYTES - 4)
        case 10:
            inst = mul(3, 2, 2)
        case 11:
            inst = add(2, 1, 1)
        case 12:
            inst = bne(2, 3, 4)
        case 13:
            inst = store(3, 0)
        case 14:
            inst = load(4, 0)
        case _:
            inst = halt()
    return inst


def consumer(pc: ac.u5) -> Instruction:
    match pc:
        case 0:
            inst = mov(0, 2)
        case 1:
            inst = subscribe(1, 0, 3)
        case 2:
            inst = wait(3)
        case 3:
            inst = load(1, 0)
        case 4:
            inst = load(2, 4)
        case 5:
            inst = load(3, 20)
        case 6:
            inst = add(1, 100, 3)
        case 7:
            inst = write_notify(0, 0, 1, SRAM_BYTES - 4, 4, 2)
        case 8:
            inst = add(0, 2, 1)
        case 9:
            inst = bne(0, 6, 1)
        # Late subscriptions. The first mask excludes SPR 0.
        case 10:
            inst = mov(4, 1)
        case 11:
            inst = subscribe(0, 4, 2)
        case 12:
            inst = subscribe(1, 4, 0)
        case 13:
            inst = subscribe(1, 4, 1)
        case 14:
            inst = wait_any(5, 0b0110)
        case 15:
            inst = wait_any(6, 0b0101)
        case 16:
            inst = wait_any(7, 0b0100)
        case _:
            inst = halt()
    return inst
