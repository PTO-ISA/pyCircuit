"""Independent Source ACIR consumers retain the authority of their actual providers."""

import json
from pathlib import Path

import pytest
from test_public_emit import _cli

pytestmark = pytest.mark.system

_CASES = {
    "nominal-constructor": (
        """import pycircuit as ac
@ac.struct
class Packet:
    data: ac.u8
@ac.struct
class Twin:
    data: ac.u8
@ac.struct
class Envelope:
    payload: Packet
""",
        ("payload: Packet", "payload: Twin"),
        """import pycircuit as ac
from attest.provider import Envelope, Packet, Twin
@ac.module
def Top(value: ac.u8) -> Envelope:
    return Envelope(payload=Packet(data=value))
""",
        ("payload=Packet(", "payload=Twin("),
    ),
    "field-kind": (
        """import pycircuit as ac
@ac.struct
class Packet:
    valid: bool
    data: ac.u8
""",
        ("valid: bool", "valid: ac.u1"),
        """import pycircuit as ac
from attest.provider import Packet
@ac.module
def Top(value: ac.u8, valid: bool) -> Packet:
    return Packet(valid=valid, data=value)
""",
        ("valid: bool", "valid: ac.u1"),
    ),
    "module-default": (
        """import pycircuit as ac
@ac.module
def Offset(value: ac.u8, *, Width: int = 3) -> ac.u8:
    return Width
""",
        ("Width: int = 3", "Width: int = 5"),
        """import pycircuit as ac
from attest.provider import Offset
@ac.module
def Top(value: ac.u8) -> ac.u8:
    return Offset(value)
""",
        None,
    ),
    "helper-parameter": (
        """import pycircuit as ac
def helper(value: ac.u8) -> ac.u8:
    return value + 1
""",
        ("value", "argument"),
        """import pycircuit as ac
from attest.provider import helper
@ac.module
def Top(value: ac.u8) -> ac.u8:
    return helper(value)
""",
        None,
    ),
    "method-argument": (
        """import pycircuit as ac
from typing import Annotated
@ac.module
def Engine():
    @ac.method
    def accept(value: bool) -> bool:
        return value
""",
        ("bool", "Annotated[int, range(2)]"),
        """import pycircuit as ac
from typing import Annotated
from attest.provider import Engine
@ac.module
def Top(flag: bool) -> bool:
    engine = Engine()
    @ac.rule
    def read() -> bool:
        return engine.accept(flag)
    return read
""",
        ("bool", "Annotated[int, range(2)]"),
    ),
    "return-form": (
        """import pycircuit as ac
@ac.module
def One(value: ac.u8) -> {"result_0": ac.u8}:
    return {"result_0": value}
""",
        (
            '-> {"result_0": ac.u8}:\n    return {"result_0": value}',
            "-> tuple[ac.u8]:\n    return (value,)",
        ),
        """import pycircuit as ac
from attest.provider import One
@ac.module
def Top(value: ac.u8) -> ac.u8:
    result = One(value)
    return result
""",
        ("result = One(", "result, = One("),
    ),
}


def _compile(source, output, *imports):
    arguments = [
        "compile",
        "-c",
        str(source),
        "--source-root",
        str(source.parent),
        "--package-prefix",
        "attest",
        "-o",
        str(output),
    ]
    for provider in imports:
        arguments.extend(("-I", str(provider)))
    _cli(*arguments)


def _link(provider, consumer, output, *, replace=False, expected=0):
    return _cli(
        "link",
        str(provider),
        str(consumer),
        "--top",
        "attest.consumer.Top",
        "--target",
        "final",
        "-o",
        str(output),
        *(["--replace"] if replace else []),
        expected=expected,
    )


def _unit_artifact(unit: Path, kind: str) -> Path:
    return unit / json.loads((unit / "unit.json").read_text())["files"][kind]


@pytest.mark.parametrize("case", _CASES)
def test_actual_provider_overrules_matching_alternate_interface_and_consumer(
    tmp_path, case
):
    provider, change_provider, consumer, change_consumer = _CASES[case]
    sources = tmp_path / "sources"
    sources.mkdir()
    provider_py, consumer_py = sources / "provider.py", sources / "consumer.py"
    original_provider, alternate_provider = (
        tmp_path / "provider",
        tmp_path / "alternate-provider",
    )
    original_consumer, alternate_consumer = (
        tmp_path / "consumer",
        tmp_path / "alternate-consumer",
    )
    provider_py.write_text(provider)
    _compile(provider_py, original_provider)
    consumer_py.write_text(consumer)
    _compile(consumer_py, original_consumer, original_provider)
    stable = tmp_path / "stable.ac"
    _link(original_provider, original_consumer, stable)
    published = stable.read_bytes()

    # Both programs are valid when every consumer uses its own provider.
    provider_py.write_text(provider.replace(*change_provider))
    _compile(provider_py, alternate_provider)
    if change_consumer:
        consumer_py.write_text(consumer.replace(*change_consumer))
    _compile(consumer_py, alternate_consumer, alternate_provider)
    _link(alternate_provider, alternate_consumer, tmp_path / "alternate.ac")

    header = _unit_artifact(original_provider, "interface")
    actual = header.read_bytes()
    alternate = _unit_artifact(alternate_provider, "interface").read_bytes()
    assert actual != alternate
    provider_body = _unit_artifact(original_provider, "body")
    original_body = provider_body.read_bytes()
    forged = tmp_path / "forged-header.ac"
    stale = tmp_path / "stale-consumer.ac"
    try:
        header.write_bytes(alternate)
        for target, replace in ((forged, False), (stable, True)):
            failure = _link(
                original_provider,
                alternate_consumer,
                target,
                replace=replace,
                expected=1,
            )
            assert (
                "Source ACIR interface is stale or differs from the body-derived interface"
                in failure.stderr
            )
            assert stable.read_bytes() == published
        assert not forged.exists()
    finally:
        header.write_bytes(actual)
    assert provider_body.read_bytes() == original_body

    # A well-formed consumer compiled with the alternate contract cannot
    # substitute it for the actual provider's authenticated declaration.
    if case in ("nominal-constructor", "field-kind"):
        diagnostic = "conflicting nominal type declaration"
    elif case == "helper-parameter":
        diagnostic = "import snapshot differs from its owning header declaration"
    else:
        diagnostic = (
            "Source ACIR Module import contract differs from its owning declaration"
        )
    for target, replace in ((stale, False), (stable, True)):
        failure = _link(
            original_provider, alternate_consumer, target, replace=replace, expected=1
        )
        assert diagnostic in failure.stderr
        assert stable.read_bytes() == published
    assert not stale.exists()


def test_helper_body_is_taken_from_the_actual_provider(tmp_path):
    provider = """import pycircuit as ac
def helper(value: ac.u8) -> ac.u8:
    return value + 1
"""
    consumer = """import pycircuit as ac
from attest.provider import helper
@ac.module
def Top(value: ac.u8) -> ac.u8:
    return helper(value)
"""
    provider_py, consumer_py = tmp_path / "provider.py", tmp_path / "consumer.py"
    actual, alternate = tmp_path / "provider", tmp_path / "alternate-provider"
    original_consumer = tmp_path / "consumer"
    alternate_consumer = tmp_path / "alternate-consumer"
    provider_py.write_text(provider)
    _compile(provider_py, actual)
    consumer_py.write_text(consumer)
    _compile(consumer_py, original_consumer, actual)
    original = tmp_path / "original.ac"
    _link(actual, original_consumer, original)

    provider_py.write_text(provider.replace("value + 1", "value + 2"))
    _compile(provider_py, alternate)
    _compile(consumer_py, alternate_consumer, alternate)
    different = tmp_path / "different.ac"
    _link(alternate, alternate_consumer, different)
    assert original.read_bytes() != different.read_bytes()

    relinked = tmp_path / "relinked.ac"
    _link(actual, alternate_consumer, relinked)
    assert relinked.read_bytes() == original.read_bytes()
