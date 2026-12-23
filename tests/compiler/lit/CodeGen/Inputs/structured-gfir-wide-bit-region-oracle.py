"""Independent modular and four-state reference for the wide Rule samples."""

import sys
from operator import add, mul, sub
from pathlib import Path

SMALL = 73
WIDE = 129
ROUNDS = 12


def emit_gfir(template, destination):
    # Keep a live, straight-line chain large enough to exercise repeated pure evaluation.
    before, _, after = template.partition("      // Extend the mix here.\n")
    value = "%start"
    instructions = []
    for index in range(ROUNDS):
        for opcode, operand in (("add", "%base"), ("mul", "%factor"), ("xor", "%seed")):
            result = f"%round_{index}_{opcode}"
            instructions.append(
                f'      {result} = "ac.bits.binary"({value}, {operand}) '
                f'{{opcode = "{opcode}"}} : (!word, !word) -> !word\n'
            )
            value = result
    destination.write_text(
        before + "".join(instructions) + after.replace("%start", value)
    )


def bits(value, width):
    return format(value % (1 << width), f"0{width}b")


def known(value):
    return not {"x", "z"}.intersection(value)


def arithmetic(op, left, right):
    if not (known(left) and known(right)):
        return "x" * len(left)
    return bits(op(int(left, 2), int(right, 2)), len(left))


def xor(left, right):
    return "".join(
        str(int(a != b)) if a in "01" and b in "01" else "x"
        for a, b in zip(left, right, strict=True)
    )


def select(pick, true, false):
    if pick == "1":
        return true
    if pick == "0":
        return false
    return "".join(a if a == b else "x" for a, b in zip(true, false, strict=True))


def preview(lhs, rhs, base, pick):
    mixed = xor(arithmetic(add, lhs, rhs), arithmetic(sub, lhs, rhs))
    factor = mixed.translate(str.maketrans("01xz", "10xx")).zfill(WIDE)
    seed = arithmetic(add, factor, base)
    product = arithmetic(mul, seed, factor)
    wrapped = arithmetic(sub, xor(product, seed), base)
    result = xor(arithmetic(mul, wrapped, seed), product)
    for _ in range(ROUNDS):
        result = xor(arithmetic(mul, arithmetic(add, result, base), factor), seed)
    less = str(int(result < base)) if known(result) and known(base) else "x"
    picked = select(pick, result, base)
    return picked, picked[:SMALL], less


emit_gfir(Path(sys.argv[1]).read_text(), Path(sys.argv[2]))
lhs = bits((1 << 72) | ((1 << 64) - 4), SMALL)
rhs = bits((1 << 72) | (1 << 65) | 255, SMALL)
base = bits((1 << 128) | 0xFFFFFFFFFFFFFFD1FEDCBA9876543210, WIDE)
samples = {
    "known": base,
    "upper": "0" + base[1:],
    "x": base[:1] + "x" + base[2:],
    "z": base[:1] + "z" + base[2:],
}

initial = bits((1 << 128) + 1, WIDE)
state = initial
last_clock = "0"
for clock, reset, pick, store, permit, sample in (
    ("0", "0", "1", "1", "1", "known"),
    ("1", "0", "1", "1", "1", "known"),
    ("1", "0", "1", "0", "1", "known"),
    ("0", "0", "1", "1", "1", "known"),
    ("1", "0", "1", "0", "1", "known"),
    ("0", "0", "1", "1", "1", "known"),
    ("1", "0", "1", "1", "x", "known"),
    ("1", "0", "1", "1", "1", "known"),
    ("0", "0", "0", "0", "1", "x"),
    ("0", "0", "0", "0", "1", "z"),
    ("0", "0", "z", "0", "1", "upper"),
    ("0", "0", "1", "0", "1", "upper"),
    ("1", "1", "1", "1", "1", "known"),
    ("1", "0", "1", "1", "1", "known"),
    ("0", "0", "1", "1", "1", "known"),
    ("1", "0", "1", "1", "1", "known"),
    ("0", "0", "1", "1", "1", "known"),
):
    packet = samples[sample]
    picked, window, less = preview(lhs, rhs, packet, pick)
    rising = clock == "1" and last_clock == "0"
    accepted = not (rising and reset == "0" and permit not in "01")
    print(
        clock,
        reset,
        lhs,
        rhs,
        packet,
        pick,
        store,
        permit,
        state,
        picked,
        window,
        less,
        int(accepted),
    )
    if accepted:
        if rising:
            if reset == "1":
                state = initial
            else:
                state = select(store, arithmetic(add, state, picked), state)
        last_clock = clock
