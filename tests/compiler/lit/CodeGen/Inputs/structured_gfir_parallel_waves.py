"""Four independent child modules scheduled as one parallel root wave."""

# ruff: noqa: F823, F841, N802 -- captured state and hardware component names.
import pycircuit as ac


@ac.module
def Counter(en: ac.u1) -> ac.u8:
    count: ac.u8 = 0

    @ac.rule
    def bump() -> None:
        if en:
            count = count + 1

    return count


@ac.module
def Top(en: ac.u1) -> tuple[ac.u8, ac.u8, ac.u8, ac.u8]:
    a = Counter(en)
    b = Counter(en)
    c = Counter(en)
    d = Counter(en)
    return a, b, c, d
