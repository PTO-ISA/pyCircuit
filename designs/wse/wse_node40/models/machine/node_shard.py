# ruff: noqa: N802, N803, F823, F841 -- pyCircuit module declarations.
"""Per-node storage shards: one bank and one staging buffer per node.

A shard owns its 64 KiB region, so a node's traffic never touches another
node's storage. The parent supplies a node-local byte address and selects the
addressed shard's value; writes carry a valid mask and only the addressed
shard commits.
"""

import pycircuit as ac


def _aligned(address: ac.u32) -> ac.u16:
    return address[0:16] & 65472


@ac.module
def NodeBank(address: ac.u32) -> ac.bits[512]:
    bank = ac.byte_mem[ac.bits[512]](depth=65536)

    @ac.rule
    def load() -> ac.bits[512]:
        shift: ac.u9 = address[0:6]
        return bank.read(_aligned(address)) >> (shift * 8)

    @ac.method
    def write(target: ac.u32, data: ac.bits[512], wide: bool, valid: bool) -> None:
        if valid:
            mask: ac.u64 = 18446744073709551615 if wide else 255
            local: ac.u16 = target[0:16]
            bank.write(local, data, mask=mask)

    return load


@ac.module
def NodeStaging(address: ac.u32) -> ac.bits[512]:
    staged = ac.byte_mem[ac.bits[512]](depth=65536)

    @ac.rule
    def load() -> ac.bits[512]:
        shift: ac.u9 = address[0:6]
        return staged.read(_aligned(address)) >> (shift * 8)

    @ac.method
    def write(target: ac.u32, data: ac.bits[512], wide: bool, valid: bool) -> None:
        if valid:
            mask: ac.u64 = 18446744073709551615 if wide else 255
            local: ac.u16 = target[0:16]
            staged.write(local, data, mask=mask)

    return load
