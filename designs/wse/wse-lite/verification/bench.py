"""Two rounds of local writes followed by masked waits on independent events."""

# ruff: noqa: F823, N802 -- captured state and WSE instruction names.
import pycircuit as ac
from wse.node import Node


# ndf: verifies=WSE-VER-001
@ac.system
def Exercise():
    node = Node()
    cycle: ac.u6 = 0
    tx: ac.u6 = 0
    pc: ac.u6 = 0

    @ac.rule
    def produce() -> None:
        # Seed the tail word. The six-byte Tile must preserve its upper half.
        if tx == 0:
            node.WriteNotify(4, 0xAABBCCDD, 4, 0)
        elif tx == 1:
            node.WriteNotify(8, 0x12345678, 4, 1)
        elif tx == 2:
            node.WriteNotify(0, 0xFFEEDDCCBBAA, 6, 1)
        elif tx == 9:
            high: ac.u32 = 0xDEADBEEF
            low: ac.bits[96] = 1
            node.WriteNotify(16, ac.concat(high, low), 16, 1)
        elif tx == 10:
            node.WriteNotify(32, 0xC0FFEE, 4, 1)
        elif tx == 11:
            node.WriteNotify(36, 101, 4, 0)
        elif tx == 17:
            node.WriteNotify(40, 102, 4, 2)
        elif tx == 26:
            node.WriteNotify(524284, 103, 4, 3)
        tx = tx + 1

    @ac.rule
    def consume() -> None:
        if pc == 0:
            node.Subscribe(1, 2, 3)
        elif pc == 1:
            node.Wait(3)
            assert cycle >= 5, "first round released before the tail write"
            ac.log("info", "round 1 ready", cycle)
            node.ReadRequest(4)
        elif pc == 2:
            tail = node.ReadResult()
            assert tail == 0xAABBFFEE
            node.ReadRequest(0)
        elif pc == 3:
            head = node.ReadResult()
            assert head == 0xDDCCBBAA
            node.ReadRequest(8)
        elif pc == 4:
            first = node.ReadResult()
            assert first == 0x12345678
        elif pc == 5:
            node.Subscribe(1, 4, 3)
        elif pc == 6:
            node.Wait(3)
            assert cycle >= 15, "second round released before the fourth Tile"
            ac.log("info", "round 2 ready", cycle)
            node.ReadRequest(28)
        elif pc == 7:
            last = node.ReadResult()
            assert last == 0xDEADBEEF
            node.ReadRequest(32)
        elif pc == 8:
            fourth = node.ReadResult()
            assert fourth == 0xC0FFEE
            # C0 is already above the threshold.
            node.Subscribe(0, 1, 0)
        elif pc == 9:
            node.Subscribe(2, 1, 2)
        elif pc == 10:
            selected = node.WaitAny(0b0101)
            assert selected == 0
            ac.log("info", "WaitAny", cycle, selected)
        elif pc == 11:
            remaining = node.WaitAny(0b0101)
            assert remaining == 2
            ac.log("info", "WaitAny", cycle, remaining)
        elif pc == 12:
            # A ready SPR outside the next mask must survive the wait.
            node.Subscribe(0, 2, 0)
        elif pc == 13:
            node.Subscribe(3, 1, 1)
        elif pc == 14:
            winner = node.WaitAny(0b1010)
            assert winner == 1
            ac.log("info", "WaitAny", cycle, winner)
            node.ReadRequest(524284)
        elif pc == 15:
            node.Wait(0)
            final = node.ReadResult()
            assert final == 103
            ac.log("info", "WSE-Lite complete", cycle, final)
        pc = pc + 1

    @ac.rule
    def watchdog() -> None:
        if cycle == 39:
            assert pc >= 16, "consumer stuck"
        cycle = cycle + 1
