import pycircuit as ac
from demo.types import Word


@ac.module
def Child(source: Word) -> Word:
    return source
