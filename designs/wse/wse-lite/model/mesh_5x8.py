"""Static 5×8 mesh. Node index = 8 * y + x."""

# ruff: noqa: F821, N802 -- forward BSP broadcast and WSE module names.
import pycircuit as ac
from wse.model.bsp import BspSync, combine, combine3, combine8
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
    p9: ProgramWord,
    p10: ProgramWord,
    p11: ProgramWord,
    p12: ProgramWord,
    p13: ProgramWord,
    p14: ProgramWord,
    p15: ProgramWord,
    p16: ProgramWord,
    p17: ProgramWord,
    p18: ProgramWord,
    p19: ProgramWord,
    p20: ProgramWord,
    p21: ProgramWord,
    p22: ProgramWord,
    p23: ProgramWord,
    p24: ProgramWord,
    p25: ProgramWord,
    p26: ProgramWord,
    p27: ProgramWord,
    p28: ProgramWord,
    p29: ProgramWord,
    p30: ProgramWord,
    p31: ProgramWord,
    p32: ProgramWord,
    p33: ProgramWord,
    p34: ProgramWord,
    p35: ProgramWord,
    p36: ProgramWord,
    p37: ProgramWord,
    p38: ProgramWord,
    p39: ProgramWord,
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
    NodeState,
    NodeState,
    NodeState,
    NodeState,
    NodeState,
    NodeState,
    NodeState,
    NodeState,
    NodeState,
    NodeState,
    NodeState,
    NodeState,
    NodeState,
    NodeState,
    NodeState,
    NodeState,
    NodeState,
    NodeState,
    NodeState,
    NodeState,
    NodeState,
    NodeState,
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
    # lA_B carries Tiles from A to B. Boundary names give direction, in or out, and node ID.
    ni0 = Link()
    no0 = Link()
    l8_0 = Link()
    l0_8 = Link()
    l1_0 = Link()
    l0_1 = Link()
    wi0 = Link()
    wo0 = Link()
    ni1 = Link()
    no1 = Link()
    l9_1 = Link()
    l1_9 = Link()
    l2_1 = Link()
    l1_2 = Link()
    ni2 = Link()
    no2 = Link()
    l10_2 = Link()
    l2_10 = Link()
    l3_2 = Link()
    l2_3 = Link()
    ni3 = Link()
    no3 = Link()
    l11_3 = Link()
    l3_11 = Link()
    l4_3 = Link()
    l3_4 = Link()
    ni4 = Link()
    no4 = Link()
    l12_4 = Link()
    l4_12 = Link()
    l5_4 = Link()
    l4_5 = Link()
    ni5 = Link()
    no5 = Link()
    l13_5 = Link()
    l5_13 = Link()
    l6_5 = Link()
    l5_6 = Link()
    ni6 = Link()
    no6 = Link()
    l14_6 = Link()
    l6_14 = Link()
    l7_6 = Link()
    l6_7 = Link()
    ni7 = Link()
    no7 = Link()
    l15_7 = Link()
    l7_15 = Link()
    ei7 = Link()
    eo7 = Link()
    l16_8 = Link()
    l8_16 = Link()
    l9_8 = Link()
    l8_9 = Link()
    wi8 = Link()
    wo8 = Link()
    l17_9 = Link()
    l9_17 = Link()
    l10_9 = Link()
    l9_10 = Link()
    l18_10 = Link()
    l10_18 = Link()
    l11_10 = Link()
    l10_11 = Link()
    l19_11 = Link()
    l11_19 = Link()
    l12_11 = Link()
    l11_12 = Link()
    l20_12 = Link()
    l12_20 = Link()
    l13_12 = Link()
    l12_13 = Link()
    l21_13 = Link()
    l13_21 = Link()
    l14_13 = Link()
    l13_14 = Link()
    l22_14 = Link()
    l14_22 = Link()
    l15_14 = Link()
    l14_15 = Link()
    l23_15 = Link()
    l15_23 = Link()
    ei15 = Link()
    eo15 = Link()
    l24_16 = Link()
    l16_24 = Link()
    l17_16 = Link()
    l16_17 = Link()
    wi16 = Link()
    wo16 = Link()
    l25_17 = Link()
    l17_25 = Link()
    l18_17 = Link()
    l17_18 = Link()
    l26_18 = Link()
    l18_26 = Link()
    l19_18 = Link()
    l18_19 = Link()
    l27_19 = Link()
    l19_27 = Link()
    l20_19 = Link()
    l19_20 = Link()
    l28_20 = Link()
    l20_28 = Link()
    l21_20 = Link()
    l20_21 = Link()
    l29_21 = Link()
    l21_29 = Link()
    l22_21 = Link()
    l21_22 = Link()
    l30_22 = Link()
    l22_30 = Link()
    l23_22 = Link()
    l22_23 = Link()
    l31_23 = Link()
    l23_31 = Link()
    ei23 = Link()
    eo23 = Link()
    l32_24 = Link()
    l24_32 = Link()
    l25_24 = Link()
    l24_25 = Link()
    wi24 = Link()
    wo24 = Link()
    l33_25 = Link()
    l25_33 = Link()
    l26_25 = Link()
    l25_26 = Link()
    l34_26 = Link()
    l26_34 = Link()
    l27_26 = Link()
    l26_27 = Link()
    l35_27 = Link()
    l27_35 = Link()
    l28_27 = Link()
    l27_28 = Link()
    l36_28 = Link()
    l28_36 = Link()
    l29_28 = Link()
    l28_29 = Link()
    l37_29 = Link()
    l29_37 = Link()
    l30_29 = Link()
    l29_30 = Link()
    l38_30 = Link()
    l30_38 = Link()
    l31_30 = Link()
    l30_31 = Link()
    l39_31 = Link()
    l31_39 = Link()
    ei31 = Link()
    eo31 = Link()
    si32 = Link()
    so32 = Link()
    l33_32 = Link()
    l32_33 = Link()
    wi32 = Link()
    wo32 = Link()
    si33 = Link()
    so33 = Link()
    l34_33 = Link()
    l33_34 = Link()
    si34 = Link()
    so34 = Link()
    l35_34 = Link()
    l34_35 = Link()
    si35 = Link()
    so35 = Link()
    l36_35 = Link()
    l35_36 = Link()
    si36 = Link()
    so36 = Link()
    l37_36 = Link()
    l36_37 = Link()
    si37 = Link()
    so37 = Link()
    l38_37 = Link()
    l37_38 = Link()
    si38 = Link()
    so38 = Link()
    l39_38 = Link()
    l38_39 = Link()
    si39 = Link()
    so39 = Link()
    ei39 = Link()
    eo39 = Link()

    # Each pair is (in, out), ordered north, south, east, west.
    n0, b0 = Node(p0, start, 0, 0, ni0, no0, l8_0, l0_8, l1_0, l0_1, wi0, wo0)
    n1, b1 = Node(p1, start, 1, 0, ni1, no1, l9_1, l1_9, l2_1, l1_2, l0_1, l1_0)
    n2, b2 = Node(p2, start, 2, 0, ni2, no2, l10_2, l2_10, l3_2, l2_3, l1_2, l2_1)
    n3, b3 = Node(p3, start, 3, 0, ni3, no3, l11_3, l3_11, l4_3, l3_4, l2_3, l3_2)
    n4, b4 = Node(p4, start, 4, 0, ni4, no4, l12_4, l4_12, l5_4, l4_5, l3_4, l4_3)
    n5, b5 = Node(p5, start, 5, 0, ni5, no5, l13_5, l5_13, l6_5, l5_6, l4_5, l5_4)
    n6, b6 = Node(p6, start, 6, 0, ni6, no6, l14_6, l6_14, l7_6, l6_7, l5_6, l6_5)
    n7, b7 = Node(p7, start, 7, 0, ni7, no7, l15_7, l7_15, ei7, eo7, l6_7, l7_6)

    n8, b8 = Node(p8, start, 0, 1, l0_8, l8_0, l16_8, l8_16, l9_8, l8_9, wi8, wo8)
    n9, b9 = Node(p9, start, 1, 1, l1_9, l9_1, l17_9, l9_17, l10_9, l9_10, l8_9, l9_8)
    n10, b10 = Node(
        p10, start, 2, 1, l2_10, l10_2, l18_10, l10_18, l11_10, l10_11, l9_10, l10_9
    )
    n11, b11 = Node(
        p11, start, 3, 1, l3_11, l11_3, l19_11, l11_19, l12_11, l11_12, l10_11, l11_10
    )
    n12, b12 = Node(
        p12, start, 4, 1, l4_12, l12_4, l20_12, l12_20, l13_12, l12_13, l11_12, l12_11
    )
    n13, b13 = Node(
        p13, start, 5, 1, l5_13, l13_5, l21_13, l13_21, l14_13, l13_14, l12_13, l13_12
    )
    n14, b14 = Node(
        p14, start, 6, 1, l6_14, l14_6, l22_14, l14_22, l15_14, l14_15, l13_14, l14_13
    )
    n15, b15 = Node(
        p15, start, 7, 1, l7_15, l15_7, l23_15, l15_23, ei15, eo15, l14_15, l15_14
    )

    n16, b16 = Node(
        p16, start, 0, 2, l8_16, l16_8, l24_16, l16_24, l17_16, l16_17, wi16, wo16
    )
    n17, b17 = Node(
        p17, start, 1, 2, l9_17, l17_9, l25_17, l17_25, l18_17, l17_18, l16_17, l17_16
    )
    n18, b18 = Node(
        p18, start, 2, 2, l10_18, l18_10, l26_18, l18_26, l19_18, l18_19, l17_18, l18_17
    )
    n19, b19 = Node(
        p19, start, 3, 2, l11_19, l19_11, l27_19, l19_27, l20_19, l19_20, l18_19, l19_18
    )
    n20, b20 = Node(
        p20, start, 4, 2, l12_20, l20_12, l28_20, l20_28, l21_20, l20_21, l19_20, l20_19
    )
    n21, b21 = Node(
        p21, start, 5, 2, l13_21, l21_13, l29_21, l21_29, l22_21, l21_22, l20_21, l21_20
    )
    n22, b22 = Node(
        p22, start, 6, 2, l14_22, l22_14, l30_22, l22_30, l23_22, l22_23, l21_22, l22_21
    )
    n23, b23 = Node(
        p23, start, 7, 2, l15_23, l23_15, l31_23, l23_31, ei23, eo23, l22_23, l23_22
    )

    n24, b24 = Node(
        p24, start, 0, 3, l16_24, l24_16, l32_24, l24_32, l25_24, l24_25, wi24, wo24
    )
    n25, b25 = Node(
        p25, start, 1, 3, l17_25, l25_17, l33_25, l25_33, l26_25, l25_26, l24_25, l25_24
    )
    n26, b26 = Node(
        p26, start, 2, 3, l18_26, l26_18, l34_26, l26_34, l27_26, l26_27, l25_26, l26_25
    )
    n27, b27 = Node(
        p27, start, 3, 3, l19_27, l27_19, l35_27, l27_35, l28_27, l27_28, l26_27, l27_26
    )
    n28, b28 = Node(
        p28, start, 4, 3, l20_28, l28_20, l36_28, l28_36, l29_28, l28_29, l27_28, l28_27
    )
    n29, b29 = Node(
        p29, start, 5, 3, l21_29, l29_21, l37_29, l29_37, l30_29, l29_30, l28_29, l29_28
    )
    n30, b30 = Node(
        p30, start, 6, 3, l22_30, l30_22, l38_30, l30_38, l31_30, l30_31, l29_30, l30_29
    )
    n31, b31 = Node(
        p31, start, 7, 3, l23_31, l31_23, l39_31, l31_39, ei31, eo31, l30_31, l31_30
    )

    n32, b32 = Node(
        p32, start, 0, 4, l24_32, l32_24, si32, so32, l33_32, l32_33, wi32, wo32
    )
    n33, b33 = Node(
        p33, start, 1, 4, l25_33, l33_25, si33, so33, l34_33, l33_34, l32_33, l33_32
    )
    n34, b34 = Node(
        p34, start, 2, 4, l26_34, l34_26, si34, so34, l35_34, l34_35, l33_34, l34_33
    )
    n35, b35 = Node(
        p35, start, 3, 4, l27_35, l35_27, si35, so35, l36_35, l35_36, l34_35, l35_34
    )
    n36, b36 = Node(
        p36, start, 4, 4, l28_36, l36_28, si36, so36, l37_36, l36_37, l35_36, l36_35
    )
    n37, b37 = Node(
        p37, start, 5, 4, l29_37, l37_29, si37, so37, l38_37, l37_38, l36_37, l37_36
    )
    n38, b38 = Node(
        p38, start, 6, 4, l30_38, l38_30, si38, so38, l39_38, l38_39, l37_38, l38_37
    )
    n39, b39 = Node(
        p39, start, 7, 4, l31_39, l39_31, si39, so39, ei39, eo39, l38_39, l39_38
    )

    # One registered start reaches all rows in the same cycle.
    row0 = combine8(b0, b1, b2, b3, b4, b5, b6, b7)
    row1 = combine8(b8, b9, b10, b11, b12, b13, b14, b15)
    row2 = combine8(b16, b17, b18, b19, b20, b21, b22, b23)
    row3 = combine8(b24, b25, b26, b27, b28, b29, b30, b31)
    row4 = combine8(b32, b33, b34, b35, b36, b37, b38, b39)
    start = BspSync(combine3(combine(row0, row1), combine(row2, row3), row4))
    return (
        n0,
        n1,
        n2,
        n3,
        n4,
        n5,
        n6,
        n7,
        n8,
        n9,
        n10,
        n11,
        n12,
        n13,
        n14,
        n15,
        n16,
        n17,
        n18,
        n19,
        n20,
        n21,
        n22,
        n23,
        n24,
        n25,
        n26,
        n27,
        n28,
        n29,
        n30,
        n31,
        n32,
        n33,
        n34,
        n35,
        n36,
        n37,
        n38,
        n39,
    )
