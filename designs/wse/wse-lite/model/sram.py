"""Node-local synchronous SRAM with 1024-byte rows and byte write masks."""

# ruff: noqa: N802 -- WSE module name.
import pycircuit as ac
from wse.model.isa import SRAM_BYTES, bit_offset
from wse.model.sha import SHA


@ac.struct
class Store:
    enabled: ac.u1
    addr: ac.u27
    data: ac.u32


@ac.module
def LocalSRAM(loading: ac.u1, store: Store, sha: SHA):
    mem = ac.sync_mem[ac.bits[8192]](depth=SRAM_BYTES >> 10)

    @ac.method
    def request(row: ac.u17) -> None:
        mem.request(row)

    @ac.method
    def result() -> ac.bits[8192]:
        return mem.result()

    @ac.rule(guard=lambda: ~loading)
    def writeback() -> None:
        # Local STORE takes priority without consuming a Tile or advancing its tail.
        if store.enabled:
            dst = store.addr
            data: ac.bits[8192] = store.data
            length: ac.u11 = 4
        else:
            tile = sha.writeback()
            dst = tile.dst
            data = tile.data
            length = tile.length

        start = dst[0:10]
        one: ac.bits[1024] = 1
        mask = ((one << length) - 1) << start
        mem.write(dst[10:27], data << bit_offset(start), mask=mask)
