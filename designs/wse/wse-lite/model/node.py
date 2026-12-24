"""Connect the WSE core, local SRAM, notification units and router."""

# ruff: noqa: N802 -- WSE module name.
import pycircuit as ac
from wse.model.bsp import BspRequest
from wse.model.core import Core
from wse.model.isa import ProgramWord
from wse.model.router import Link, LocalFIFO, Router
from wse.model.sha import SHA
from wse.model.sram import LocalSRAM
from wse.model.ssa import SSA


@ac.struct
class NodeState:
    pc: ac.u5
    halted: ac.u1
    regs: ac.table[8, ac.bits[128]]
    counts: ac.table[4, ac.u32]
    bsp_ready: ac.u8


# ndf: implements=WSE-SPEC-001,WSE-SPEC-002,WSE-SPEC-003,WSE-SPEC-006
@ac.module
def Node(
    program: ProgramWord,
    bsp_start: ac.u8,
    x: ac.u3,
    y: ac.u3,
    north_in: Link,
    north_out: Link,
    south_in: Link,
    south_out: Link,
    east_in: Link,
    east_out: Link,
    west_in: Link,
    west_out: Link,
) -> tuple[NodeState, BspRequest]:
    # Mesh interface. The Router can forward Tiles while the Core waits or halts.
    tx = LocalFIFO()
    rx = LocalFIFO()
    Router(
        program.loading,
        x,
        y,
        tx,
        rx,
        north_in,
        north_out,
        south_in,
        south_out,
        east_in,
        east_out,
        west_in,
        west_out,
    )

    # Core supplies the current subscribe and store requests combinationally.
    ssa = SSA()
    sha, counts = SHA(rx, sub, ssa)  # noqa: F821
    sram = LocalSRAM(program.loading, store, sha)  # noqa: F821
    core, store, sub, bsp = Core(program, tx, sha, sram, ssa, bsp_start)

    state = NodeState(
        pc=core.pc,
        halted=core.halted,
        regs=core.regs,
        counts=counts,
        bsp_ready=bsp.ready,
    )
    return state, bsp
