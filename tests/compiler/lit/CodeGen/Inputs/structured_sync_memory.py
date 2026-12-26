"""Check synchronous memory transactions across a preserved Method boundary."""

# ruff: noqa: F823, F841, N802 -- captured state and hardware component names.
import pycircuit as ac


@ac.module
def Bank():
    cells = ac.sync_mem[ac.u16](depth=4)

    @ac.method
    def request(row: ac.u2) -> None:
        cells.request(row)

    @ac.method
    def result() -> ac.u16:
        return cells.result()

    @ac.method
    def store(value: ac.u16) -> None:
        cells.write(1, value, mask=1)


@ac.module
def Reader(bank: Bank):
    @ac.method
    def advance() -> ac.u16:
        bank.request(1)
        return bank.result()


@ac.system
def Bench():
    bank = Bank()
    reader = Reader(bank)
    local = ac.sync_mem[ac.u16](depth=4)
    phase: ac.u4 = 0
    commits: ac.u4 = 0

    @ac.rule
    def access() -> None:
        commits = commits + 1
        if phase == 0:
            # No response yet. Cancel the state change, write and nested request.
            local.write(0, 0xFFFF)
            assert reader.advance() == 0
        elif phase == 1:
            # A leaked request would let this Rule commit.
            assert bank.result() == 0
        elif phase == 2:
            bank.request(1)
            bank.store(0xABCD)
            local.request(0)
            local.write(0, 0x5678, mask=2)
        elif phase == 3:
            # Read old data while requesting the updated rows.
            assert reader.advance() == 0
            local.request(0)
            assert local.result() == 0
        elif phase == 4:
            assert local.result() == 0x5600
            assert bank.result() == 0xCD
        else:
            # A snapshot is still available at phase 5, then expires.
            assert bank.result() == 0xCD

    @ac.rule
    def tick() -> None:
        ac.log("info", "commits", commits)
        phase = phase + 1


@ac.module
def Conflict():
    bank = Bank()
    reader = Reader(bank)

    @ac.rule
    def collide() -> None:
        bank.request(0)
        assert reader.advance() == 0
