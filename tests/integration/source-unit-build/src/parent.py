import pycircuit as ac
from demo.child import Child
from demo.types import Word


@ac.module
def Parent() -> ac.u8:
    source = Word(value=3)
    child = Child(source)
    return child.value
