"""Receive Tiles and count completed SRAM writes."""

# ruff: noqa: F823, N802 -- captured state and WSE module name.
import pycircuit as ac
from wse.model.isa import bit_offset, row_space
from wse.model.router import LocalFIFO, Tile


@ac.module
def SHA(rx: LocalFIFO) -> ac.table[4, ac.u32]:
    # A nonzero length holds the unwritten tail of a cross-row Tile.
    tile: Tile = Tile(x=0, y=0, dst=0, data=0, length=0, counter=0)
    counts: ac.table[4, ac.u32] = 0

    @ac.method
    def writeback() -> Tile:
        if tile.length == 0:
            tile = rx.receive()
        request = tile
        space = row_space(tile.dst[0:10])
        if tile.length > space:
            advance: ac.u27 = space
            tile.dst = tile.dst + advance
            tile.data = tile.data >> bit_offset(space)
            tile.length = tile.length - space
        else:
            # The last row and its completion count commit together.
            c = tile.counter
            assert counts[c] != 0xFFFFFFFF, "counter overflow"
            counts[c] = counts[c] + 1
            tile.length = 0
        return request

    return counts
