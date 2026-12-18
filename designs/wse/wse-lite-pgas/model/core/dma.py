# ruff: noqa: F821, F823, F841, N802
"""Four PE submission ports, two descriptor slots each, one shared issue port."""

import pycircuit as ac

from types import DmaRow
from pe import SyncCommand, Token


@ac.struct
class Descriptor:
    event_id: ac.u64
    peer: ac.u6
    rows: ac.u32
    length: ac.u32
    src: ac.u32
    dst: ac.u32
    src_stride: ac.u32
    dst_stride: ac.u32
    notify: ac.u1
    offset: ac.u32
    value: ac.u32


@ac.struct
class Command:
    # Idle, GET, PUT, WAIT_EVENT, RELEASE_EVENT, WAIT_ALL.
    kind: ac.u3
    fixed: ac.u1
    slot: ac.u1
    desc: Descriptor
    pto: Token
    ctrl: SyncCommand


@ac.struct
class CoreRequests:
    auto_release: ac.u1
    pe0: Command
    pe1: Command
    pe2: Command
    pe3: Command


@ac.struct
class Completion:
    finished: ac.u1
    event_id: ac.u64
    notify: ac.u1
    offset: ac.u32
    value: ac.u32


@ac.struct
class SlotView:
    active: ac.u1
    occupied: ac.u1
    ready: ac.u1
    done: ac.u1
    row: DmaRow
    result: Completion


@ac.struct
class DmaStatus:
    busy: ac.u1
    advance: ac.u4
    fault: ac.u4
    allocated: ac.u8
    selected: DmaRow
    c0: Completion
    c1: Completion
    c2: Completion
    c3: Completion
    c4: Completion
    c5: Completion
    c6: Completion
    c7: Completion


@ac.module
def Slot(
    cmd: Command,
    tag: ac.u3,
    allocate: ac.u1,
    release_event: ac.u1,
    auto_release: ac.u1,
    launched: ac.u1,
    outstanding: ac.u1,
) -> SlotView:
    # Free, runnable, in flight, completed but still owned by the PE.
    phase: ac.u2 = 0
    kind: ac.u2 = 0
    # Reads of the event key and row count are on the admission path.
    # Keep them independent of the addresses, strides and notification.
    event_id: ac.u64 = 0
    peer: ac.u6 = 0
    rows: ac.u32 = 0
    length: ac.u32 = 0
    src: ac.u32 = 0
    dst: ac.u32 = 0
    src_stride: ac.u32 = 0
    dst_stride: ac.u32 = 0
    notify: ac.u1 = 0
    offset: ac.u32 = 0
    value: ac.u32 = 0
    # An accepted row owns its PGAS tag through final GET writeback or PUT ACK.
    returned = phase == 2 and not outstanding
    final = returned and rows == 1
    result = Completion(
        finished=1 if final else 0,
        event_id=event_id,
        notify=1 if final and notify else 0,
        offset=offset,
        value=value,
    )
    row = DmaRow(
        kind=kind,
        peer=peer,
        local_addr=src if kind == 2 else dst,
        remote_addr=dst if kind == 2 else src,
        length=length,
        slot=tag,
    )
    view = SlotView(
        active=1 if phase == 1 or phase == 2 else 0,
        occupied=1 if phase != 0 and not (final and auto_release) else 0,
        ready=1 if phase == 1 else 0,
        done=1 if phase == 3 or final else 0,
        row=row,
        result=result,
    )

    @ac.rule
    def update() -> None:
        # In capture mode a replacement can arrive on the completion edge.
        # The departing notification above still reads the previous descriptor.
        if allocate:
            event_id = cmd.desc.event_id
            peer = cmd.desc.peer
            rows = cmd.desc.rows
            length = cmd.desc.length
            src = cmd.desc.src
            dst = cmd.desc.dst
            src_stride = cmd.desc.src_stride
            dst_stride = cmd.desc.dst_stride
            notify = cmd.desc.notify
            offset = cmd.desc.offset
            value = cmd.desc.value
            kind = cmd.kind[:2]
            phase = 1
        elif release_event or (final and auto_release):
            phase = 0
        elif final:
            phase = 3
        elif returned:
            rows = rows - 1
            src = src + src_stride
            dst = dst + dst_stride
            phase = 1
        elif launched:
            phase = 2

    return view


def matches_event(event_id: ac.u64, slot: SlotView) -> ac.u1:
    return 1 if slot.occupied and slot.result.event_id == event_id else 0


@ac.module
def Lookup(
    cmd: Command,
    s0: SlotView,
    s1: SlotView,
    s2: SlotView,
    s3: SlotView,
    s4: SlotView,
    s5: SlotView,
    s6: SlotView,
    s7: SlotView,
) -> ac.u8:
    key = cmd.desc.event_id
    return ac.concat(
        matches_event(key, s7),
        matches_event(key, s6),
        matches_event(key, s5),
        matches_event(key, s4),
        matches_event(key, s3),
        matches_event(key, s2),
        matches_event(key, s1),
        matches_event(key, s0),
    )


@ac.struct
class Admission:
    allocate: ac.u2
    free: ac.u8
    advance: ac.u1
    fault: ac.u1


@ac.module
def Admit(
    cmd: Command,
    low: SlotView,
    high: SlotView,
    matches: ac.u8,
    done: ac.u8,
    auto_release: ac.u1,
) -> Admission:
    submit = cmd.kind == 1 or cmd.kind == 2
    second = cmd.slot if cmd.fixed else low.occupied
    full = high.occupied if second else low.occupied
    use = submit and not full
    completed = (matches & done) != 0
    drained = (not low.occupied or low.done) and (not high.occupied or high.done)
    advance = (
        use
        or ((cmd.kind == 3 or cmd.kind == 4) and completed)
        or (cmd.kind == 5 and drained)
    )
    fault = (
        (submit and full and not auto_release)
        or (cmd.kind == 3 and matches == 0)
        or (cmd.kind == 4 and not completed)
    )
    return Admission(
        allocate=(2 if second else 1) if use else 0,
        free=matches if cmd.kind == 4 and completed else 0,
        advance=1 if advance else 0,
        fault=1 if fault else 0,
    )


@ac.module
def Schedule(runnable: ac.u8) -> ac.u8:
    # Rotate across runnable DMA slots. The four Vec units issue independently.
    priority: ac.u8 = 255
    preferred = runnable & priority
    candidates = preferred if preferred != 0 else runnable
    grant = candidates & (~candidates + 1)

    @ac.rule
    def rotate() -> None:
        if grant != 0:
            priority = ~(grant | (grant - 1))

    return grant


@ac.module
def SelectRow(
    grant: ac.u8,
    s0: SlotView,
    s1: SlotView,
    s2: SlotView,
    s3: SlotView,
    s4: SlotView,
    s5: SlotView,
    s6: SlotView,
    s7: SlotView,
) -> DmaRow:
    a = s1.row if grant[1:2] else s0.row
    b = s3.row if grant[3:4] else s2.row
    c = s5.row if grant[5:6] else s4.row
    d = s7.row if grant[7:8] else s6.row
    lo = b if grant[2:4] != 0 else a
    hi = d if grant[6:8] != 0 else c
    row = hi if grant[4:8] != 0 else lo
    idle = DmaRow(kind=0, peer=0, local_addr=0, remote_addr=0, length=0, slot=0)
    return row if grant != 0 else idle


@ac.module
def Dispatch(
    requests: CoreRequests,
    launched: ac.u1,
    s0: SlotView,
    s1: SlotView,
    s2: SlotView,
    s3: SlotView,
    s4: SlotView,
    s5: SlotView,
    s6: SlotView,
    s7: SlotView,
) -> tuple[DmaRow, ac.u1, ac.u1, ac.u1, ac.u1, DmaStatus, ac.u8, ac.u8, ac.u8]:
    auto = requests.auto_release
    runnable = ac.concat(
        s7.ready, s6.ready, s5.ready, s4.ready, s3.ready, s2.ready, s1.ready, s0.ready
    )
    done = ac.concat(
        s7.done, s6.done, s5.done, s4.done, s3.done, s2.done, s1.done, s0.done
    )
    grant = Schedule(runnable)
    issued = grant if launched else 0
    row = SelectRow(grant, s0, s1, s2, s3, s4, s5, s6, s7)
    m0 = Lookup(requests.pe0, s0, s1, s2, s3, s4, s5, s6, s7)
    p0 = Admit(requests.pe0, s0, s1, m0, done, auto)
    m1 = Lookup(requests.pe1, s0, s1, s2, s3, s4, s5, s6, s7)
    p1 = Admit(requests.pe1, s2, s3, m1, done, auto)
    m2 = Lookup(requests.pe2, s0, s1, s2, s3, s4, s5, s6, s7)
    p2 = Admit(requests.pe2, s4, s5, m2, done, auto)
    m3 = Lookup(requests.pe3, s0, s1, s2, s3, s4, s5, s6, s7)
    p3 = Admit(requests.pe3, s6, s7, m3, done, auto)
    alloc = ac.concat(p3.allocate, p2.allocate, p1.allocate, p0.allocate)
    freed = p0.free | p1.free | p2.free | p3.free
    # Multiple PEs may wait on the same event, but it has one release.
    duplicate = (
        (p1.free & p0.free)
        | (p2.free & (p0.free | p1.free))
        | (p3.free & (p0.free | p1.free | p2.free))
    )
    status = DmaStatus(
        busy=s0.active
        | s1.active
        | s2.active
        | s3.active
        | s4.active
        | s5.active
        | s6.active
        | s7.active,
        advance=ac.concat(p3.advance, p2.advance, p1.advance, p0.advance),
        fault=ac.concat(
            p3.fault if (p3.free & duplicate) == 0 else ac.four_state("1"),
            p2.fault if (p2.free & duplicate) == 0 else ac.four_state("1"),
            p1.fault if (p1.free & duplicate) == 0 else ac.four_state("1"),
            p0.fault if (p0.free & duplicate) == 0 else ac.four_state("1"),
        ),
        allocated=alloc,
        selected=row,
        c0=s0.result,
        c1=s1.result,
        c2=s2.result,
        c3=s3.result,
        c4=s4.result,
        c5=s5.result,
        c6=s6.result,
        c7=s7.result,
    )
    # Each PE depends only on its own admission. Keep the combined mask
    # in the public status for observers.
    return (
        row,
        p0.advance,
        p1.advance,
        p2.advance,
        p3.advance,
        status,
        alloc,
        freed,
        issued,
    )


@ac.module
def Dma(
    requests: CoreRequests, outstanding: ac.u8, launched: ac.u1
) -> tuple[DmaRow, ac.u1, ac.u1, ac.u1, ac.u1, DmaStatus]:
    auto = requests.auto_release
    s0 = Slot(
        requests.pe0, 0, alloc[0:1], freed[0:1], auto, issued[0:1], outstanding[0:1]
    )
    s1 = Slot(
        requests.pe0, 1, alloc[1:2], freed[1:2], auto, issued[1:2], outstanding[1:2]
    )
    s2 = Slot(
        requests.pe1, 2, alloc[2:3], freed[2:3], auto, issued[2:3], outstanding[2:3]
    )
    s3 = Slot(
        requests.pe1, 3, alloc[3:4], freed[3:4], auto, issued[3:4], outstanding[3:4]
    )
    s4 = Slot(
        requests.pe2, 4, alloc[4:5], freed[4:5], auto, issued[4:5], outstanding[4:5]
    )
    s5 = Slot(
        requests.pe2, 5, alloc[5:6], freed[5:6], auto, issued[5:6], outstanding[5:6]
    )
    s6 = Slot(
        requests.pe3, 6, alloc[6:7], freed[6:7], auto, issued[6:7], outstanding[6:7]
    )
    s7 = Slot(
        requests.pe3, 7, alloc[7:8], freed[7:8], auto, issued[7:8], outstanding[7:8]
    )
    row, advance0, advance1, advance2, advance3, status, alloc, freed, issued = (
        Dispatch(requests, launched, s0, s1, s2, s3, s4, s5, s6, s7)
    )
    return row, advance0, advance1, advance2, advance3, status
