"""A four-way hierarchy publishes 256 rows independently of host readback."""

import pycircuit as ac


@ac.module
def RowBank(  # noqa: N802
    enable: bool, raddr: ac.u2, waddr: ac.u2, data: ac.u8, cfg: ac.u8
) -> ac.u8:
    rows: ac.table[4, ac.u8] = 0

    @ac.rule
    def publish() -> None:
        rows[waddr] = (data ^ cfg) if enable else rows[waddr]

    return rows[raddr]


@ac.module
def BankGroup(  # noqa: N802
    enable: bool, raddr: ac.u4, waddr: ac.u4, data: ac.u8, cfg: ac.u8
) -> ac.u8:
    write_bank = waddr[2:4]
    a = RowBank(enable and write_bank == 0, raddr[:2], waddr[:2], data, cfg)
    b = RowBank(enable and write_bank == 1, raddr[:2], waddr[:2], data, cfg)
    c = RowBank(enable and write_bank == 2, raddr[:2], waddr[:2], data, cfg)
    d = RowBank(enable and write_bank == 3, raddr[:2], waddr[:2], data, cfg)
    read_bank = raddr[2:4]
    return a if read_bank == 0 else b if read_bank == 1 else c if read_bank == 2 else d


@ac.module
def BankCluster(  # noqa: N802
    enable: bool, raddr: ac.u6, waddr: ac.u6, data: ac.u8, cfg: ac.u8
) -> ac.u8:
    write_group = waddr[4:6]
    a = BankGroup(enable and write_group == 0, raddr[:4], waddr[:4], data, cfg)
    b = BankGroup(enable and write_group == 1, raddr[:4], waddr[:4], data, cfg)
    c = BankGroup(enable and write_group == 2, raddr[:4], waddr[:4], data, cfg)
    d = BankGroup(enable and write_group == 3, raddr[:4], waddr[:4], data, cfg)
    read_group = raddr[4:6]
    return (
        a if read_group == 0 else b if read_group == 1 else c if read_group == 2 else d
    )


@ac.module
def VersionCounter() -> ac.u8:  # noqa: N802
    version: ac.u8 = 0

    @ac.rule
    def advance() -> None:
        version = version + 1  # noqa: F823, F841 -- Module-owned version counter.

    return version


@ac.module
def ReadbackBank(  # noqa: N802
    raddr: ac.u8, waddr: ac.u8, data: ac.u8, cfg: ac.u8
) -> tuple[ac.u8, ac.u8]:
    write_group = waddr[6:8]
    a = BankCluster(write_group == 0, raddr[:6], waddr[:6], data, cfg)
    b = BankCluster(write_group == 1, raddr[:6], waddr[:6], data, cfg)
    c = BankCluster(write_group == 2, raddr[:6], waddr[:6], data, cfg)
    d = BankCluster(write_group == 3, raddr[:6], waddr[:6], data, cfg)
    read_group = raddr[6:8]
    row = (
        a if read_group == 0 else b if read_group == 1 else c if read_group == 2 else d
    )
    version = VersionCounter()
    return row ^ cfg, version
