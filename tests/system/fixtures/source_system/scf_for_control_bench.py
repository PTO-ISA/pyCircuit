# ruff: noqa: F823, F841
import pycircuit as ac


@ac.system
def ExerciseScfForControl():
    phase: ac.u3 = 0
    total: ac.u8 = 3

    @ac.rule
    def advance() -> None:
        amount: ac.u8 = 0
        last: ac.u3 = 7
        for index in range(6):
            last = index
            if index == phase:
                break
            if index == 1:
                continue
            index_value: ac.u8 = index
            amount = amount + index_value
        else:
            amount = amount + 40
        before = total
        total = total + amount
        ac.log("info", "scf for", before, amount, last, total)

    @ac.rule
    def tick() -> None:
        phase = phase + 1
