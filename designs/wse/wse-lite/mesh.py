"""Static 2×2 mesh. Node index = 2 * y + x."""

# ruff: noqa: N802 -- WSE module names.
import pycircuit as ac
from wse.node import Node, NodeState, ProgramWord
from wse.router import Link


@ac.module
def Mesh(
    a: ProgramWord, b: ProgramWord, c: ProgramWord, d: ProgramWord
) -> tuple[NodeState, NodeState, NodeState, NodeState]:
    # Each link name gives its source and destination in that order.
    l01 = Link()
    l10 = Link()
    l23 = Link()
    l32 = Link()
    l02 = Link()
    l20 = Link()
    l13 = Link()
    l31 = Link()

    n0 = Node(a, 0, 0, l10, l01, l20, l02)
    n1 = Node(b, 1, 0, l01, l10, l31, l13)
    n2 = Node(c, 0, 1, l32, l23, l02, l20)
    n3 = Node(d, 1, 1, l23, l32, l13, l31)
    return n0, n1, n2, n3
