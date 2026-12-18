# ruff: noqa: F821, F823, F841, N802
"""Static 5 by 8 mesh. Node IDs increase eastward, then southward."""

import pycircuit as ac

from router import Node
from core import CoreStatus, MissingGroups
from pgas import Forward, Packet
from dma import CoreRequests


@ac.module
def Mesh(
    task0: CoreRequests,
    task1: CoreRequests,
    task2: CoreRequests,
    task3: CoreRequests,
    task4: CoreRequests,
    task5: CoreRequests,
    task6: CoreRequests,
    task7: CoreRequests,
    task8: CoreRequests,
    task9: CoreRequests,
    task10: CoreRequests,
    task11: CoreRequests,
    task12: CoreRequests,
    task13: CoreRequests,
    task14: CoreRequests,
    task15: CoreRequests,
    task16: CoreRequests,
    task17: CoreRequests,
    task18: CoreRequests,
    task19: CoreRequests,
    task20: CoreRequests,
    task21: CoreRequests,
    task22: CoreRequests,
    task23: CoreRequests,
    task24: CoreRequests,
    task25: CoreRequests,
    task26: CoreRequests,
    task27: CoreRequests,
    task28: CoreRequests,
    task29: CoreRequests,
    task30: CoreRequests,
    task31: CoreRequests,
    task32: CoreRequests,
    task33: CoreRequests,
    task34: CoreRequests,
    task35: CoreRequests,
    task36: CoreRequests,
    task37: CoreRequests,
    task38: CoreRequests,
    task39: CoreRequests,
) -> tuple[
    CoreStatus,
    CoreStatus,
    CoreStatus,
    CoreStatus,
    CoreStatus,
    CoreStatus,
    CoreStatus,
    CoreStatus,
    CoreStatus,
    CoreStatus,
    CoreStatus,
    CoreStatus,
    CoreStatus,
    CoreStatus,
    CoreStatus,
    CoreStatus,
    CoreStatus,
    CoreStatus,
    CoreStatus,
    CoreStatus,
    CoreStatus,
    CoreStatus,
    CoreStatus,
    CoreStatus,
    CoreStatus,
    CoreStatus,
    CoreStatus,
    CoreStatus,
    CoreStatus,
    CoreStatus,
    CoreStatus,
    CoreStatus,
    CoreStatus,
    CoreStatus,
    CoreStatus,
    CoreStatus,
    CoreStatus,
    CoreStatus,
    CoreStatus,
    CoreStatus,
]:
    # Edge inputs have no traffic or credits. The peer supplies return credits.
    edge = Forward(
        port=0,
        packet=Packet(kind=0, source=0, dest=0, addr=0, length=0, last=0, slot=0),
    )
    # Reduce missing membership across the same snapshot of all 160 heads.
    row0 = (
        MissingGroups(task0)
        | MissingGroups(task1)
        | MissingGroups(task2)
        | MissingGroups(task3)
        | MissingGroups(task4)
        | MissingGroups(task5)
        | MissingGroups(task6)
        | MissingGroups(task7)
    )
    row1 = (
        MissingGroups(task8)
        | MissingGroups(task9)
        | MissingGroups(task10)
        | MissingGroups(task11)
        | MissingGroups(task12)
        | MissingGroups(task13)
        | MissingGroups(task14)
        | MissingGroups(task15)
    )
    row2 = (
        MissingGroups(task16)
        | MissingGroups(task17)
        | MissingGroups(task18)
        | MissingGroups(task19)
        | MissingGroups(task20)
        | MissingGroups(task21)
        | MissingGroups(task22)
        | MissingGroups(task23)
    )
    row3 = (
        MissingGroups(task24)
        | MissingGroups(task25)
        | MissingGroups(task26)
        | MissingGroups(task27)
        | MissingGroups(task28)
        | MissingGroups(task29)
        | MissingGroups(task30)
        | MissingGroups(task31)
    )
    row4 = (
        MissingGroups(task32)
        | MissingGroups(task33)
        | MissingGroups(task34)
        | MissingGroups(task35)
        | MissingGroups(task36)
        | MissingGroups(task37)
        | MissingGroups(task38)
        | MissingGroups(task39)
    )
    released = ~(row0 | row1 | row2 | row3 | row4)
    # Row 0.
    wire0, credit0, n0_status = Node(
        task0, released, 0, edge, wire1, wire8, edge, 0, credit1, credit8, 0
    )
    wire1, credit1, n1_status = Node(
        task1, released, 1, edge, wire2, wire9, wire0, 0, credit2, credit9, credit0
    )
    wire2, credit2, n2_status = Node(
        task2, released, 2, edge, wire3, wire10, wire1, 0, credit3, credit10, credit1
    )
    wire3, credit3, n3_status = Node(
        task3, released, 3, edge, wire4, wire11, wire2, 0, credit4, credit11, credit2
    )
    wire4, credit4, n4_status = Node(
        task4, released, 4, edge, wire5, wire12, wire3, 0, credit5, credit12, credit3
    )
    wire5, credit5, n5_status = Node(
        task5, released, 5, edge, wire6, wire13, wire4, 0, credit6, credit13, credit4
    )
    wire6, credit6, n6_status = Node(
        task6, released, 6, edge, wire7, wire14, wire5, 0, credit7, credit14, credit5
    )
    wire7, credit7, n7_status = Node(
        task7, released, 7, edge, edge, wire15, wire6, 0, 0, credit15, credit6
    )
    # Row 1.
    wire8, credit8, n8_status = Node(
        task8, released, 8, wire0, wire9, wire16, edge, credit0, credit9, credit16, 0
    )
    wire9, credit9, n9_status = Node(
        task9,
        released,
        9,
        wire1,
        wire10,
        wire17,
        wire8,
        credit1,
        credit10,
        credit17,
        credit8,
    )
    wire10, credit10, n10_status = Node(
        task10,
        released,
        10,
        wire2,
        wire11,
        wire18,
        wire9,
        credit2,
        credit11,
        credit18,
        credit9,
    )
    wire11, credit11, n11_status = Node(
        task11,
        released,
        11,
        wire3,
        wire12,
        wire19,
        wire10,
        credit3,
        credit12,
        credit19,
        credit10,
    )
    wire12, credit12, n12_status = Node(
        task12,
        released,
        12,
        wire4,
        wire13,
        wire20,
        wire11,
        credit4,
        credit13,
        credit20,
        credit11,
    )
    wire13, credit13, n13_status = Node(
        task13,
        released,
        13,
        wire5,
        wire14,
        wire21,
        wire12,
        credit5,
        credit14,
        credit21,
        credit12,
    )
    wire14, credit14, n14_status = Node(
        task14,
        released,
        14,
        wire6,
        wire15,
        wire22,
        wire13,
        credit6,
        credit15,
        credit22,
        credit13,
    )
    wire15, credit15, n15_status = Node(
        task15,
        released,
        15,
        wire7,
        edge,
        wire23,
        wire14,
        credit7,
        0,
        credit23,
        credit14,
    )
    # Row 2.
    wire16, credit16, n16_status = Node(
        task16,
        released,
        16,
        wire8,
        wire17,
        wire24,
        edge,
        credit8,
        credit17,
        credit24,
        0,
    )
    wire17, credit17, n17_status = Node(
        task17,
        released,
        17,
        wire9,
        wire18,
        wire25,
        wire16,
        credit9,
        credit18,
        credit25,
        credit16,
    )
    wire18, credit18, n18_status = Node(
        task18,
        released,
        18,
        wire10,
        wire19,
        wire26,
        wire17,
        credit10,
        credit19,
        credit26,
        credit17,
    )
    wire19, credit19, n19_status = Node(
        task19,
        released,
        19,
        wire11,
        wire20,
        wire27,
        wire18,
        credit11,
        credit20,
        credit27,
        credit18,
    )
    wire20, credit20, n20_status = Node(
        task20,
        released,
        20,
        wire12,
        wire21,
        wire28,
        wire19,
        credit12,
        credit21,
        credit28,
        credit19,
    )
    wire21, credit21, n21_status = Node(
        task21,
        released,
        21,
        wire13,
        wire22,
        wire29,
        wire20,
        credit13,
        credit22,
        credit29,
        credit20,
    )
    wire22, credit22, n22_status = Node(
        task22,
        released,
        22,
        wire14,
        wire23,
        wire30,
        wire21,
        credit14,
        credit23,
        credit30,
        credit21,
    )
    wire23, credit23, n23_status = Node(
        task23,
        released,
        23,
        wire15,
        edge,
        wire31,
        wire22,
        credit15,
        0,
        credit31,
        credit22,
    )
    # Row 3.
    wire24, credit24, n24_status = Node(
        task24,
        released,
        24,
        wire16,
        wire25,
        wire32,
        edge,
        credit16,
        credit25,
        credit32,
        0,
    )
    wire25, credit25, n25_status = Node(
        task25,
        released,
        25,
        wire17,
        wire26,
        wire33,
        wire24,
        credit17,
        credit26,
        credit33,
        credit24,
    )
    wire26, credit26, n26_status = Node(
        task26,
        released,
        26,
        wire18,
        wire27,
        wire34,
        wire25,
        credit18,
        credit27,
        credit34,
        credit25,
    )
    wire27, credit27, n27_status = Node(
        task27,
        released,
        27,
        wire19,
        wire28,
        wire35,
        wire26,
        credit19,
        credit28,
        credit35,
        credit26,
    )
    wire28, credit28, n28_status = Node(
        task28,
        released,
        28,
        wire20,
        wire29,
        wire36,
        wire27,
        credit20,
        credit29,
        credit36,
        credit27,
    )
    wire29, credit29, n29_status = Node(
        task29,
        released,
        29,
        wire21,
        wire30,
        wire37,
        wire28,
        credit21,
        credit30,
        credit37,
        credit28,
    )
    wire30, credit30, n30_status = Node(
        task30,
        released,
        30,
        wire22,
        wire31,
        wire38,
        wire29,
        credit22,
        credit31,
        credit38,
        credit29,
    )
    wire31, credit31, n31_status = Node(
        task31,
        released,
        31,
        wire23,
        edge,
        wire39,
        wire30,
        credit23,
        0,
        credit39,
        credit30,
    )
    # Row 4.
    wire32, credit32, n32_status = Node(
        task32, released, 32, wire24, wire33, edge, edge, credit24, credit33, 0, 0
    )
    wire33, credit33, n33_status = Node(
        task33,
        released,
        33,
        wire25,
        wire34,
        edge,
        wire32,
        credit25,
        credit34,
        0,
        credit32,
    )
    wire34, credit34, n34_status = Node(
        task34,
        released,
        34,
        wire26,
        wire35,
        edge,
        wire33,
        credit26,
        credit35,
        0,
        credit33,
    )
    wire35, credit35, n35_status = Node(
        task35,
        released,
        35,
        wire27,
        wire36,
        edge,
        wire34,
        credit27,
        credit36,
        0,
        credit34,
    )
    wire36, credit36, n36_status = Node(
        task36,
        released,
        36,
        wire28,
        wire37,
        edge,
        wire35,
        credit28,
        credit37,
        0,
        credit35,
    )
    wire37, credit37, n37_status = Node(
        task37,
        released,
        37,
        wire29,
        wire38,
        edge,
        wire36,
        credit29,
        credit38,
        0,
        credit36,
    )
    wire38, credit38, n38_status = Node(
        task38,
        released,
        38,
        wire30,
        wire39,
        edge,
        wire37,
        credit30,
        credit39,
        0,
        credit37,
    )
    wire39, credit39, n39_status = Node(
        task39, released, 39, wire31, edge, edge, wire38, credit31, 0, 0, credit38
    )
    return (
        n0_status,
        n1_status,
        n2_status,
        n3_status,
        n4_status,
        n5_status,
        n6_status,
        n7_status,
        n8_status,
        n9_status,
        n10_status,
        n11_status,
        n12_status,
        n13_status,
        n14_status,
        n15_status,
        n16_status,
        n17_status,
        n18_status,
        n19_status,
        n20_status,
        n21_status,
        n22_status,
        n23_status,
        n24_status,
        n25_status,
        n26_status,
        n27_status,
        n28_status,
        n29_status,
        n30_status,
        n31_status,
        n32_status,
        n33_status,
        n34_status,
        n35_status,
        n36_status,
        n37_status,
        n38_status,
        n39_status,
    )
