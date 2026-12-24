"""Static 3×3 mesh. Node index = 3 * y + x."""

# ruff: noqa: F821, N802 -- forward BSP broadcast and WSE module names.
import pycircuit as ac
from wse.model.bsp import BspSync, combine3
from wse.model.isa import ProgramWord
from wse.model.node import Node, NodeState
from wse.model.router import Link


@ac.module
def Mesh(
    p0: ProgramWord,
    p1: ProgramWord,
    p2: ProgramWord,
    p3: ProgramWord,
    p4: ProgramWord,
    p5: ProgramWord,
    p6: ProgramWord,
    p7: ProgramWord,
    p8: ProgramWord,
) -> tuple[
    NodeState,
    NodeState,
    NodeState,
    NodeState,
    NodeState,
    NodeState,
    NodeState,
    NodeState,
    NodeState,
]:
    # lAB carries Tiles from node A to node B.
    l01 = Link()
    l10 = Link()
    l12 = Link()
    l21 = Link()
    l34 = Link()
    l43 = Link()
    l45 = Link()
    l54 = Link()
    l67 = Link()
    l76 = Link()
    l78 = Link()
    l87 = Link()
    l03 = Link()
    l30 = Link()
    l14 = Link()
    l41 = Link()
    l25 = Link()
    l52 = Link()
    l36 = Link()
    l63 = Link()
    l47 = Link()
    l74 = Link()
    l58 = Link()
    l85 = Link()

    # Each missing neighbor has an idle input and an unused output.
    n0_in = Link()
    n0_out = Link()
    w0_in = Link()
    w0_out = Link()
    n1_in = Link()
    n1_out = Link()
    n2_in = Link()
    n2_out = Link()
    e2_in = Link()
    e2_out = Link()
    w3_in = Link()
    w3_out = Link()
    e5_in = Link()
    e5_out = Link()
    s6_in = Link()
    s6_out = Link()
    w6_in = Link()
    w6_out = Link()
    s7_in = Link()
    s7_out = Link()
    s8_in = Link()
    s8_out = Link()
    e8_in = Link()
    e8_out = Link()

    # Each port pair is (in, out), ordered north, south, east, west.
    n0, b0 = Node(p0, start, 0, 0, n0_in, n0_out, l30, l03, l10, l01, w0_in, w0_out)
    n1, b1 = Node(p1, start, 1, 0, n1_in, n1_out, l41, l14, l21, l12, l01, l10)
    n2, b2 = Node(p2, start, 2, 0, n2_in, n2_out, l52, l25, e2_in, e2_out, l12, l21)
    n3, b3 = Node(p3, start, 0, 1, l03, l30, l63, l36, l43, l34, w3_in, w3_out)
    n4, b4 = Node(p4, start, 1, 1, l14, l41, l74, l47, l54, l45, l34, l43)
    n5, b5 = Node(p5, start, 2, 1, l25, l52, l85, l58, e5_in, e5_out, l45, l54)
    n6, b6 = Node(p6, start, 0, 2, l36, l63, s6_in, s6_out, l76, l67, w6_in, w6_out)
    n7, b7 = Node(p7, start, 1, 2, l47, l74, s7_in, s7_out, l87, l78, l67, l76)
    n8, b8 = Node(p8, start, 2, 2, l58, l85, s8_in, s8_out, e8_in, e8_out, l78, l87)
    # One registered start reaches all rows in the same cycle.
    row0 = combine3(b0, b1, b2)
    row1 = combine3(b3, b4, b5)
    row2 = combine3(b6, b7, b8)
    start = BspSync(combine3(row0, row1, row2))
    return n0, n1, n2, n3, n4, n5, n6, n7, n8
