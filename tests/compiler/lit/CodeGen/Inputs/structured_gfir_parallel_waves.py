"""Five chained counters; the parent computes each input between child calls."""

# ruff: noqa: F823, F841, N802 -- captured state and hardware component names.
import pycircuit as ac


@ac.module
def Counter(step: ac.u8) -> ac.u8:
    count: ac.u8 = 0

    @ac.rule
    def bump() -> None:
        count = count + step

    return count + 1


@ac.module
def Top(en: ac.u8) -> tuple[ac.u8, ac.u8, ac.u8, ac.u8, ac.u8]:
    a = Counter(en)
    b = Counter(a + 1)
    c = Counter(b + 1)
    d = Counter(c + 1)
    e = Counter(d + 1)
    return a, b, c, d, e
