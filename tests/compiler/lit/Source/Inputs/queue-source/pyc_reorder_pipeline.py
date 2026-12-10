"""pyc_reorder_pipeline: hardware fixture; migration notes in tests/compiler/oracles/queue_source/MIGRATION-NOTES.md."""

# ruff: noqa: F821, N802 -- ordinary forward hardware queue-result wires.
import pycircuit as ac


@ac.struct
class Token:
    sequence: ac.u32
    value: ac.u32


@ac.struct
class Entry:
    key: ac.u64
    token: Token
    occupied: ac.u1


@ac.struct
class Move:
    take: ac.u1
    push: ac.u1
    token: Token
    next_key: ac.u64
    fault: ac.u1


@ac.struct
class ReorderResult:
    ready: ac.u1
    available: ac.u1
    head: Token
    next_key: ac.u64
    fault: ac.u1


@ac.rule
def ReorderStep(  # noqa: N802
    entries,
    next_key,
    in_valid,
    in_token,
    out_ready,
) -> Move:
    """One edge of reorder bookkeeping: search / admit / retire, table first-read.

    Every query below reads the committed pre-edge state, and the two writes are
    applied afterwards on disjoint slots (an occupied slot and a free slot can
    never be the same index), so the rule is a total function with no priority
    needed between ``retire`` and ``admit``: the frozen block stages both in the
    same ``doWork`` and commits both in the same ``doXfer`` (``:413-455``).
    """
    match_index, match_valid = entries.first(
        where=lambda entry: entry.occupied and entry.key == next_key
    )
    free_index, free_valid = entries.first(where=lambda entry: not entry.occupied)
    incoming_key: ac.u64 = in_token.sequence
    duplicate_index, duplicate_valid = entries.first(
        where=lambda entry: entry.occupied and entry.key == incoming_key
    )
    stale = incoming_key < next_key
    if in_valid and free_valid:
        assert not stale, "reorder_stale_key"
        assert not duplicate_valid, "reorder_duplicate_key"
    # `fault` is observation only; `admit` and `retire` below never read it.
    invalid = in_valid and free_valid and (stale or duplicate_valid)
    admit = in_valid and free_valid and not (stale or duplicate_valid)
    retire = match_valid and out_ready
    retired_token: Token = entries[match_index].token
    observed_next_key: ac.u64 = next_key
    if retire:
        entries[match_index].occupied = 0
        next_key = next_key + 1
    if admit:
        entries[free_index].key = incoming_key
        entries[free_index].token = in_token
        entries[free_index].occupied = 1
    return Move(
        take=admit,
        push=retire,
        token=retired_token,
        next_key=observed_next_key,
        fault=invalid,
    )


@ac.struct
class QueueResult:
    ready: ac.u1
    available: ac.u1
    head: Token


@ac.module
def InputQueue(valid: ac.u1, data: Token, take: ac.u1) -> QueueResult:
    ready, available, head = ac.queue[Token](
        valid, data, take, depth=8, latency=1, ready_policy="local_occupancy"
    )
    return QueueResult(ready=ready, available=available, head=head)


@ac.module
def OutputQueue(valid: ac.u1, data: Token, take: ac.u1) -> QueueResult:
    ready, available, head = ac.queue[Token](
        valid, data, take, depth=4, latency=1, ready_policy="local_occupancy"
    )
    return QueueResult(ready=ready, available=available, head=head)


@ac.module
def ReorderController(in_valid: ac.u1, in_token: Token, out_ready: ac.u1) -> Move:
    # The controller owns exactly the original table and sequence state.
    entries = ac.table[16, Entry](init=0)
    next_key: ac.u64 = 0
    move = ReorderStep(entries, next_key, in_valid, in_token, out_ready)
    return move


@ac.module
def ReorderPipeline(valid: ac.u1, data: Token, take: ac.u1) -> ReorderResult:
    # Forward wiring belongs to direct Module connections. The Rule receives
    # resolved controller inputs, without changing queue admission or latency.
    incoming = InputQueue(valid, data, move.take)
    outgoing = OutputQueue(move.push, move.token, take)
    move = ReorderController(incoming.available, incoming.head, outgoing.ready)
    return ReorderResult(
        ready=incoming.ready,
        available=outgoing.available,
        head=outgoing.head,
        next_key=move.next_key,
        fault=move.fault,
    )
