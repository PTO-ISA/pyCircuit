# ruff: noqa: F841 -- autonomous instances are real hardware.
from pycircuit import module, rule
from serial_methods.dynamic_provider import (
    AutonomousOwner,
    CandidateEntryOwner,
    ManualOwner,
)


@module
def IndependentTop() -> None:
    left = AutonomousOwner()
    right = AutonomousOwner()
    spectator = AutonomousOwner()


@module
def AtomicTop() -> None:
    left = ManualOwner()
    right = ManualOwner()
    spectator = AutonomousOwner()

    @rule
    def step() -> None:
        left.advance()
        right.advance()



@module
def EntryTop() -> None:
    left = CandidateEntryOwner()
    right = CandidateEntryOwner()
    spectator = CandidateEntryOwner()
