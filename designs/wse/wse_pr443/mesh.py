# ruff: noqa: F821, F823, F841, N802
"""Bounded task-driven Calendar mesh; opcode 1, two installed multicast trees."""

import pycircuit as ac

from align import AlignDomain, DomainStatus


@ac.struct
class TaskRequest:
    valid: ac.u1
    opcode: ac.u3
    route: ac.u18
    tx_count: ac.u3
    dst_base: ac.u5
    word_bytes: ac.u3
    rx_base: ac.u5
    rx_capacity: ac.u6
    expected_bytes: ac.u8
    data: ac.table[4, ac.u32]


@ac.struct
class Flit:
    opcode: ac.u3
    epoch: ac.u16
    source: ac.u4
    segment: ac.u2
    route: ac.u18
    dst_word: ac.u5
    effective_bytes: ac.u3
    data: ac.u32


@ac.struct
class Ingress:
    valid: ac.u1
    flit: Flit


@ac.struct
class NodePlan:
    report: ac.u1
    count: ac.u3
    route: ac.u18


@ac.struct
class NodeStatus:
    ready: ac.u1
    phase: ac.u4
    epoch: ac.u16
    tx_enqueued: ac.u3
    tx_sent: ac.u3
    rx_bytes: ac.u8
    rx_posted: ac.u1
    done: ac.u1
    fault: ac.u1
    read_data: ac.u32


@ac.struct
class NetworkStatus:
    sent: ac.u24
    readable: ac.u24
    delivered: ac.u9
    injected: ac.u9
    faults: ac.u9
    empty: ac.u1


@ac.module
def ExpectedBytes(
    source0: NodePlan, source7: NodePlan, own_land: ac.u18, node: ac.u4
) -> ac.u8:
    # Count remote full-word payload only; self-origin writes are non-counting.
    bytes0 = ac.concat(ac.four_state("000"), source0.count, ac.four_state("00"))
    bytes7 = ac.concat(ac.four_state("000"), source7.count, ac.four_state("00"))
    expected0 = bytes0 if node != 0 and (source0.route & own_land) != 0 else 0
    expected7 = bytes7 if node != 7 and (source7.route & own_land) != 0 else 0
    return expected0 + expected7


@ac.module
def NetworkOccupancy(sent: ac.u24, popped: ac.u24) -> ac.u1:
    occupied: ac.u8 = 0

    @ac.rule
    def account() -> None:
        incoming: ac.u8 = ac.popcount(sent)
        outgoing: ac.u8 = ac.popcount(popped)
        occupied = occupied + incoming - outgoing

    return 1 if occupied == 0 else 0


@ac.module
def Node(
    request: TaskRequest,
    domain: DomainStatus,
    own_id: ac.u4,
    own_bit: ac.u9,
    tx_take: ac.u1,
    delivery: Ingress,
    rx_take: ac.u1,
    faults: ac.u9,
    expected_remote: ac.u8,
    read_index: ac.u5,
) -> tuple[Ingress, NodeStatus, NodePlan, ac.u1]:
    task: TaskRequest = TaskRequest()
    phase: ac.u4 = 0
    epoch: ac.u16 = 0
    enqueued: ac.u3 = 0
    transmitted: ac.u3 = 0
    received_bytes: ac.u8 = 0
    rx_posted: ac.u1 = 0
    seen_segments: ac.u8 = 0
    occupied_words: ac.u32 = 0
    segment_destination: ac.table[8, ac.u5] = 0
    transmit: ac.table[4, Flit] = 0
    receive: ac.table[32, ac.u32] = 0

    # Admission validates the bounded installed routes and storage geometry.
    rx_end = ac.concat(ac.four_state("0"), request.rx_base) + request.rx_capacity
    tx_end = ac.concat(ac.four_state("0"), request.dst_base) + ac.concat(
        ac.four_state("000"), request.tx_count
    )
    capacity_bytes = ac.concat(request.rx_capacity, ac.four_state("00"))
    path = request.route & 0x2AAAA
    landing_without_path = ((request.route & 0x15555) << 1) & ~request.route
    route_bad = request.tx_count != 0 and (
        (own_id != 0 and own_id != 7)
        or (own_id == 0 and path != 0x0022A)
        or (own_id == 7 and path != 0x2A880)
        or landing_without_path != 0
    )
    request_bad = (
        request.opcode != 1
        or request.tx_count > 4
        or request.word_bytes != 4
        or request.rx_capacity > 32
        or rx_end > 32
        or tx_end > 32
        or request.expected_bytes > capacity_bytes
        or route_bad
    )
    task_fault = phase == 0 and domain.phase == 0 and request.valid and request_bad
    expected_fault = phase == 3 and task.expected_bytes != expected_remote
    epoch_fault = phase == 2 and domain.release and epoch == 65535

    # The ingress is the ungated hard-reservation delivery. Validation must not
    # depend on global fault resolution, which inhibits the actual write below.
    packet = delivery.flit
    source_high = (packet.source == 7) & delivery.valid
    identity = ac.concat(source_high, packet.segment)
    duplicate = seen_segments[identity]
    conflict = occupied_words[packet.dst_word] & ~duplicate
    # The receive word cannot change within a round except for its first write.
    # Together with the retained destination this detects conflicting repeats
    # without storing a second copy of every payload word.
    duplicate_conflict = duplicate & (
        segment_destination[identity] != packet.dst_word
        or receive[packet.dst_word] != packet.data
    )
    receive_end = ac.concat(ac.four_state("0"), task.rx_base) + task.rx_capacity
    destination = ac.concat(ac.four_state("0"), packet.dst_word)
    next_remote_bytes = (
        (ac.concat(ac.four_state("0"), received_bytes) + 4)
        if packet.source != own_id
        else ac.concat(ac.four_state("0"), received_bytes)
    )
    expected_wide = ac.concat(ac.four_state("0"), task.expected_bytes)
    receive_bad = (
        not rx_posted
        or packet.opcode != 1
        or packet.epoch != epoch
        or (packet.source != 0 and packet.source != 7)
        or packet.effective_bytes != 4
        or packet.dst_word < task.rx_base
        or destination >= receive_end
        or conflict
        or duplicate_conflict
        or (not duplicate and next_remote_bytes > expected_wide)
    )
    receive_fault = delivery.valid & receive_bad
    local_fault = task_fault or expected_fault or epoch_fault or receive_fault

    injection = Ingress(
        valid=1 if phase == 5 and transmitted < task.tx_count else 0,
        flit=transmit[transmitted[:2]],
    )
    plan = NodePlan(
        report=1 if phase == 1 else 0, count=task.tx_count, route=task.route
    )
    status = NodeStatus(
        ready=1 if phase == 0 and domain.phase == 0 else 0,
        phase=phase,
        epoch=epoch,
        tx_enqueued=enqueued,
        tx_sent=transmitted,
        rx_bytes=received_bytes,
        rx_posted=rx_posted,
        done=1 if phase == 6 else 0,
        fault=1 if phase == 7 else 0,
        read_data=receive[read_index],
    )

    @ac.rule
    def execute() -> None:
        if faults != 0:
            phase = 7
        else:
            stage = phase
            if stage == 0:
                if request.valid and domain.phase == 0:
                    task = request
                    phase = 1
                    enqueued = 0
                    transmitted = 0
                    received_bytes = 0
                    rx_posted = 0
                    seen_segments = 0
                    occupied_words = 0
            elif stage == 1:
                if (domain.seen & own_bit) != 0:
                    phase = 2
            elif stage == 2:
                if domain.release:
                    epoch = epoch + 1
                    phase = 3
            elif stage == 3:
                rx_posted = 1
                phase = 4
            elif stage == 4:
                if enqueued < task.tx_count:
                    transmit[enqueued[:2]] = Flit(
                        opcode=task.opcode,
                        epoch=epoch,
                        source=own_id,
                        segment=enqueued[:2],
                        route=task.route,
                        dst_word=task.dst_base
                        + ac.concat(ac.four_state("000"), enqueued[:2]),
                        effective_bytes=4,
                        data=task.data[enqueued[:2]],
                    )
                    enqueued = enqueued + 1
                if enqueued == task.tx_count:
                    phase = 5
            elif stage == 5:
                if (
                    transmitted == task.tx_count
                    and received_bytes == task.expected_bytes
                ):
                    phase = 6
            elif stage == 6:
                if domain.retire:
                    phase = 0
                    rx_posted = 0

            # Both counters describe committed payload movement, not descriptor
            # acceptance. Keep the RX context live even after local completion.
            if tx_take:
                transmitted = transmitted + 1
            if rx_take and not duplicate:
                receive[packet.dst_word] = packet.data
                segment_destination[identity] = packet.dst_word
                seen_segments = seen_segments | (ac.four_state("00000001") << identity)
                occupied_words = occupied_words | (
                    ac.four_state("00000000000000000000000000000001") << packet.dst_word
                )
                if packet.source != own_id:
                    received_bytes = received_bytes + 4

    return injection, status, plan, 1 if local_fault else 0


@ac.module
def CalReg(domain: DomainStatus, count: ac.u3, start: ac.u16, slot: ac.u8) -> ac.u8:
    # Four installed reservations; the retained task count selects their extent.
    # An enabled reservation still faults if its packet is missing or invalid.
    ordinal = domain.tick - start
    count_wide = ac.concat(ac.four_state("0000000000000"), count)
    active = domain.phase == 2 and domain.tick >= start and ordinal < count_wide
    return slot if active else 0


@ac.module
def ResolveReservations(
    history: ac.u9,
    new_faults: ac.u9,
    raw_sent: ac.u24,
    raw_popped: ac.u24,
    raw_landed: ac.u9,
    raw_injected: ac.u9,
) -> tuple[ac.u24, ac.u24, ac.u9, ac.u9, ac.u9]:
    faults = new_faults if history == 0 else history
    healthy = faults == 0
    sent = raw_sent if healthy else 0
    popped = raw_popped if healthy else 0
    landed = raw_landed if healthy else 0
    injected = raw_injected if healthy else 0
    return sent, popped, landed, injected, faults


@ac.module
def Router(
    slot: ac.u8,
    own_path: ac.u18,
    own_land: ac.u18,
    path_north: ac.u18,
    path_east: ac.u18,
    path_south: ac.u18,
    path_west: ac.u18,
    local: Ingress,
    north: Ingress,
    east: Ingress,
    south: Ingress,
    west: Ingress,
    space_north: ac.u1,
    space_east: ac.u1,
    space_south: ac.u1,
    space_west: ac.u1,
) -> tuple[
    Flit, Ingress, ac.u1, ac.u1, ac.u1, ac.u1, ac.u1, ac.u1, ac.u1, ac.u1, ac.u1, ac.u1
]:
    @ac.rule
    def route() -> tuple[
        Flit,
        Ingress,
        ac.u1,
        ac.u1,
        ac.u1,
        ac.u1,
        ac.u1,
        ac.u1,
        ac.u1,
        ac.u1,
        ac.u1,
        ac.u1,
    ]:
        selected = (
            west
            if slot[4:5]
            else (
                south
                if slot[3:4]
                else (
                    east
                    if slot[2:3]
                    else north if slot[1:2] else local if slot[0:1] else Ingress()
                )
            )
        )
        packet = selected.flit
        north_marked = (packet.route & path_north) != 0
        east_marked = (packet.route & path_east) != 0
        south_marked = (packet.route & path_south) != 0
        west_marked = (packet.route & path_west) != 0
        target_north = north_marked & ~slot[1:2]
        target_east = east_marked & ~slot[2:3]
        target_south = south_marked & ~slot[3:4]
        target_west = west_marked & ~slot[4:5]
        due = slot[:5] != 0
        opcode_matches = packet.opcode == slot[5:8]
        own_path_marked = (packet.route & own_path) != 0
        own_land_marked = (packet.route & own_land) != 0
        granted = (
            selected.valid
            & opcode_matches
            & own_path_marked
            & (~target_north | space_north)
            & (~target_east | space_east)
            & (~target_south | space_south)
            & (~target_west | space_west)
        )
        fire = due & granted
        return (
            packet,
            Ingress(valid=fire & own_land_marked, flit=packet),
            due & ~granted,
            fire & slot[0:1],
            fire & target_north,
            fire & target_east,
            fire & target_south,
            fire & target_west,
            fire & slot[1:2],
            fire & slot[2:3],
            fire & slot[3:4],
            fire & slot[4:5],
        )

    return route


# BEGIN GENERATED MESH WIRING
@ac.module
def Mesh(
    task0: TaskRequest,
    task1: TaskRequest,
    task2: TaskRequest,
    task3: TaskRequest,
    task4: TaskRequest,
    task5: TaskRequest,
    task6: TaskRequest,
    task7: TaskRequest,
    task8: TaskRequest,
    read_index: ac.u5,
) -> tuple[
    DomainStatus,
    NetworkStatus,
    NodeStatus,
    NodeStatus,
    NodeStatus,
    NodeStatus,
    NodeStatus,
    NodeStatus,
    NodeStatus,
    NodeStatus,
    NodeStatus,
]:
    link_0_1 = ac.queue[Flit](
        depth=4,
        latency=2,
        ready_policy="local_occupancy",
        in_valid=sent[0:1],
        in_data=r0_packet,
        out_ready=popped[0:1],
    )
    link_0_3 = ac.queue[Flit](
        depth=4,
        latency=2,
        ready_policy="local_occupancy",
        in_valid=sent[1:2],
        in_data=r0_packet,
        out_ready=popped[1:2],
    )
    link_1_0 = ac.queue[Flit](
        depth=4,
        latency=2,
        ready_policy="local_occupancy",
        in_valid=sent[2:3],
        in_data=r1_packet,
        out_ready=popped[2:3],
    )
    link_1_2 = ac.queue[Flit](
        depth=4,
        latency=2,
        ready_policy="local_occupancy",
        in_valid=sent[3:4],
        in_data=r1_packet,
        out_ready=popped[3:4],
    )
    link_1_4 = ac.queue[Flit](
        depth=4,
        latency=3,
        ready_policy="local_occupancy",
        in_valid=sent[4:5],
        in_data=r1_packet,
        out_ready=popped[4:5],
    )
    link_2_1 = ac.queue[Flit](
        depth=4,
        latency=2,
        ready_policy="local_occupancy",
        in_valid=sent[5:6],
        in_data=r2_packet,
        out_ready=popped[5:6],
    )
    link_2_5 = ac.queue[Flit](
        depth=4,
        latency=2,
        ready_policy="local_occupancy",
        in_valid=sent[6:7],
        in_data=r2_packet,
        out_ready=popped[6:7],
    )
    link_3_0 = ac.queue[Flit](
        depth=4,
        latency=2,
        ready_policy="local_occupancy",
        in_valid=sent[7:8],
        in_data=r3_packet,
        out_ready=popped[7:8],
    )
    link_3_4 = ac.queue[Flit](
        depth=4,
        latency=2,
        ready_policy="local_occupancy",
        in_valid=sent[8:9],
        in_data=r3_packet,
        out_ready=popped[8:9],
    )
    link_3_6 = ac.queue[Flit](
        depth=4,
        latency=2,
        ready_policy="local_occupancy",
        in_valid=sent[9:10],
        in_data=r3_packet,
        out_ready=popped[9:10],
    )
    link_4_1 = ac.queue[Flit](
        depth=4,
        latency=2,
        ready_policy="local_occupancy",
        in_valid=sent[10:11],
        in_data=r4_packet,
        out_ready=popped[10:11],
    )
    link_4_3 = ac.queue[Flit](
        depth=4,
        latency=2,
        ready_policy="local_occupancy",
        in_valid=sent[11:12],
        in_data=r4_packet,
        out_ready=popped[11:12],
    )
    link_4_5 = ac.queue[Flit](
        depth=4,
        latency=2,
        ready_policy="local_occupancy",
        in_valid=sent[12:13],
        in_data=r4_packet,
        out_ready=popped[12:13],
    )
    link_4_7 = ac.queue[Flit](
        depth=4,
        latency=2,
        ready_policy="local_occupancy",
        in_valid=sent[13:14],
        in_data=r4_packet,
        out_ready=popped[13:14],
    )
    link_5_2 = ac.queue[Flit](
        depth=4,
        latency=2,
        ready_policy="local_occupancy",
        in_valid=sent[14:15],
        in_data=r5_packet,
        out_ready=popped[14:15],
    )
    link_5_4 = ac.queue[Flit](
        depth=4,
        latency=2,
        ready_policy="local_occupancy",
        in_valid=sent[15:16],
        in_data=r5_packet,
        out_ready=popped[15:16],
    )
    link_5_8 = ac.queue[Flit](
        depth=4,
        latency=2,
        ready_policy="local_occupancy",
        in_valid=sent[16:17],
        in_data=r5_packet,
        out_ready=popped[16:17],
    )
    link_6_3 = ac.queue[Flit](
        depth=4,
        latency=2,
        ready_policy="local_occupancy",
        in_valid=sent[17:18],
        in_data=r6_packet,
        out_ready=popped[17:18],
    )
    link_6_7 = ac.queue[Flit](
        depth=4,
        latency=2,
        ready_policy="local_occupancy",
        in_valid=sent[18:19],
        in_data=r6_packet,
        out_ready=popped[18:19],
    )
    link_7_4 = ac.queue[Flit](
        depth=4,
        latency=2,
        ready_policy="local_occupancy",
        in_valid=sent[19:20],
        in_data=r7_packet,
        out_ready=popped[19:20],
    )
    link_7_6 = ac.queue[Flit](
        depth=4,
        latency=2,
        ready_policy="local_occupancy",
        in_valid=sent[20:21],
        in_data=r7_packet,
        out_ready=popped[20:21],
    )
    link_7_8 = ac.queue[Flit](
        depth=4,
        latency=2,
        ready_policy="local_occupancy",
        in_valid=sent[21:22],
        in_data=r7_packet,
        out_ready=popped[21:22],
    )
    link_8_5 = ac.queue[Flit](
        depth=4,
        latency=2,
        ready_policy="local_occupancy",
        in_valid=sent[22:23],
        in_data=r8_packet,
        out_ready=popped[22:23],
    )
    link_8_7 = ac.queue[Flit](
        depth=4,
        latency=2,
        ready_policy="local_occupancy",
        in_valid=sent[23:24],
        in_data=r8_packet,
        out_ready=popped[23:24],
    )
    network_empty = NetworkOccupancy(sent, popped)
    domain, history = AlignDomain(
        ac.concat(
            n8_plan.report,
            n7_plan.report,
            n6_plan.report,
            n5_plan.report,
            n4_plan.report,
            n3_plan.report,
            n2_plan.report,
            n1_plan.report,
            n0_plan.report,
        ),
        ac.concat(
            n8_status.done,
            n7_status.done,
            n6_status.done,
            n5_status.done,
            n4_status.done,
            n3_status.done,
            n2_status.done,
            n1_status.done,
            n0_status.done,
        ),
        network_empty,
        faults,
    )
    expected0 = ExpectedBytes(n0_plan, n7_plan, 0x00001, 0)
    n0_tx, n0_status, n0_plan, n0_fault = Node(
        task0,
        domain,
        0,
        1,
        injected[0:1],
        r0_delivery,
        landed[0:1],
        faults,
        expected0,
        read_index,
    )
    expected1 = ExpectedBytes(n0_plan, n7_plan, 0x00004, 1)
    n1_tx, n1_status, n1_plan, n1_fault = Node(
        task1,
        domain,
        1,
        2,
        injected[1:2],
        r1_delivery,
        landed[1:2],
        faults,
        expected1,
        read_index,
    )
    expected2 = ExpectedBytes(n0_plan, n7_plan, 0x00010, 2)
    n2_tx, n2_status, n2_plan, n2_fault = Node(
        task2,
        domain,
        2,
        4,
        injected[2:3],
        r2_delivery,
        landed[2:3],
        faults,
        expected2,
        read_index,
    )
    expected3 = ExpectedBytes(n0_plan, n7_plan, 0x00040, 3)
    n3_tx, n3_status, n3_plan, n3_fault = Node(
        task3,
        domain,
        3,
        8,
        injected[3:4],
        r3_delivery,
        landed[3:4],
        faults,
        expected3,
        read_index,
    )
    expected4 = ExpectedBytes(n0_plan, n7_plan, 0x00100, 4)
    n4_tx, n4_status, n4_plan, n4_fault = Node(
        task4,
        domain,
        4,
        16,
        injected[4:5],
        r4_delivery,
        landed[4:5],
        faults,
        expected4,
        read_index,
    )
    expected5 = ExpectedBytes(n0_plan, n7_plan, 0x00400, 5)
    n5_tx, n5_status, n5_plan, n5_fault = Node(
        task5,
        domain,
        5,
        32,
        injected[5:6],
        r5_delivery,
        landed[5:6],
        faults,
        expected5,
        read_index,
    )
    expected6 = ExpectedBytes(n0_plan, n7_plan, 0x01000, 6)
    n6_tx, n6_status, n6_plan, n6_fault = Node(
        task6,
        domain,
        6,
        64,
        injected[6:7],
        r6_delivery,
        landed[6:7],
        faults,
        expected6,
        read_index,
    )
    expected7 = ExpectedBytes(n0_plan, n7_plan, 0x04000, 7)
    n7_tx, n7_status, n7_plan, n7_fault = Node(
        task7,
        domain,
        7,
        128,
        injected[7:8],
        r7_delivery,
        landed[7:8],
        faults,
        expected7,
        read_index,
    )
    expected8 = ExpectedBytes(n0_plan, n7_plan, 0x10000, 8)
    n8_tx, n8_status, n8_plan, n8_fault = Node(
        task8,
        domain,
        8,
        256,
        injected[8:9],
        r8_delivery,
        landed[8:9],
        faults,
        expected8,
        read_index,
    )
    slot0 = CalReg(domain, n0_plan.count, 10, 0x21)
    (
        r0_packet,
        r0_delivery,
        r0_fault,
        r0_inject,
        r0_push_north,
        r0_push_east,
        r0_push_south,
        r0_push_west,
        r0_pop_north,
        r0_pop_east,
        r0_pop_south,
        r0_pop_west,
    ) = Router(
        slot0,
        0x00002,
        0x00001,
        0x00000,
        0x00008,
        0x00080,
        0x00000,
        n0_tx,
        Ingress(),
        Ingress(valid=link_1_0.valid, flit=link_1_0.data),
        Ingress(valid=link_3_0.valid, flit=link_3_0.data),
        Ingress(),
        0,
        link_0_1.ready,
        link_0_3.ready,
        0,
    )
    slot1 = CalReg(domain, n0_plan.count, 14, 0x30)
    (
        r1_packet,
        r1_delivery,
        r1_fault,
        r1_inject,
        r1_push_north,
        r1_push_east,
        r1_push_south,
        r1_push_west,
        r1_pop_north,
        r1_pop_east,
        r1_pop_south,
        r1_pop_west,
    ) = Router(
        slot1,
        0x00008,
        0x00004,
        0x00000,
        0x00020,
        0x00200,
        0x00002,
        n1_tx,
        Ingress(),
        Ingress(valid=link_2_1.valid, flit=link_2_1.data),
        Ingress(valid=link_4_1.valid, flit=link_4_1.data),
        Ingress(valid=link_0_1.valid, flit=link_0_1.data),
        0,
        link_1_2.ready,
        link_1_4.ready,
        link_1_0.ready,
    )
    slot2 = CalReg(domain, n0_plan.count, 16, 0x30)
    (
        r2_packet,
        r2_delivery,
        r2_fault,
        r2_inject,
        r2_push_north,
        r2_push_east,
        r2_push_south,
        r2_push_west,
        r2_pop_north,
        r2_pop_east,
        r2_pop_south,
        r2_pop_west,
    ) = Router(
        slot2,
        0x00020,
        0x00010,
        0x00000,
        0x00000,
        0x00800,
        0x00008,
        n2_tx,
        Ingress(),
        Ingress(),
        Ingress(valid=link_5_2.valid, flit=link_5_2.data),
        Ingress(valid=link_1_2.valid, flit=link_1_2.data),
        0,
        0,
        link_2_5.ready,
        link_2_1.ready,
    )
    slot3 = CalReg(domain, n7_plan.count, 28, 0x28)
    (
        r3_packet,
        r3_delivery,
        r3_fault,
        r3_inject,
        r3_push_north,
        r3_push_east,
        r3_push_south,
        r3_push_west,
        r3_pop_north,
        r3_pop_east,
        r3_pop_south,
        r3_pop_west,
    ) = Router(
        slot3,
        0x00080,
        0x00040,
        0x00002,
        0x00200,
        0x02000,
        0x00000,
        n3_tx,
        Ingress(valid=link_0_3.valid, flit=link_0_3.data),
        Ingress(valid=link_4_3.valid, flit=link_4_3.data),
        Ingress(valid=link_6_3.valid, flit=link_6_3.data),
        Ingress(),
        link_3_0.ready,
        link_3_4.ready,
        link_3_6.ready,
        0,
    )
    slot4 = CalReg(domain, n0_plan.count, 17, 0x22)
    (
        r4_packet,
        r4_delivery,
        r4_fault,
        r4_inject,
        r4_push_north,
        r4_push_east,
        r4_push_south,
        r4_push_west,
        r4_pop_north,
        r4_pop_east,
        r4_pop_south,
        r4_pop_west,
    ) = Router(
        slot4,
        0x00200,
        0x00100,
        0x00008,
        0x00800,
        0x08000,
        0x00080,
        n4_tx,
        Ingress(valid=link_1_4.valid, flit=link_1_4.data),
        Ingress(valid=link_5_4.valid, flit=link_5_4.data),
        Ingress(valid=link_7_4.valid, flit=link_7_4.data),
        Ingress(valid=link_3_4.valid, flit=link_3_4.data),
        link_4_1.ready,
        link_4_5.ready,
        link_4_7.ready,
        link_4_3.ready,
    )
    slot5 = CalReg(domain, n7_plan.count, 28, 0x28)
    (
        r5_packet,
        r5_delivery,
        r5_fault,
        r5_inject,
        r5_push_north,
        r5_push_east,
        r5_push_south,
        r5_push_west,
        r5_pop_north,
        r5_pop_east,
        r5_pop_south,
        r5_pop_west,
    ) = Router(
        slot5,
        0x00800,
        0x00400,
        0x00020,
        0x00000,
        0x20000,
        0x00200,
        n5_tx,
        Ingress(valid=link_2_5.valid, flit=link_2_5.data),
        Ingress(),
        Ingress(valid=link_8_5.valid, flit=link_8_5.data),
        Ingress(valid=link_4_5.valid, flit=link_4_5.data),
        link_5_2.ready,
        0,
        link_5_8.ready,
        link_5_4.ready,
    )
    slot6 = CalReg(domain, n7_plan.count, 26, 0x24)
    (
        r6_packet,
        r6_delivery,
        r6_fault,
        r6_inject,
        r6_push_north,
        r6_push_east,
        r6_push_south,
        r6_push_west,
        r6_pop_north,
        r6_pop_east,
        r6_pop_south,
        r6_pop_west,
    ) = Router(
        slot6,
        0x02000,
        0x01000,
        0x00080,
        0x08000,
        0x00000,
        0x00000,
        n6_tx,
        Ingress(valid=link_3_6.valid, flit=link_3_6.data),
        Ingress(valid=link_7_6.valid, flit=link_7_6.data),
        Ingress(),
        Ingress(),
        link_6_3.ready,
        link_6_7.ready,
        0,
        0,
    )
    slot7 = CalReg(domain, n7_plan.count, 24, 0x21)
    (
        r7_packet,
        r7_delivery,
        r7_fault,
        r7_inject,
        r7_push_north,
        r7_push_east,
        r7_push_south,
        r7_push_west,
        r7_pop_north,
        r7_pop_east,
        r7_pop_south,
        r7_pop_west,
    ) = Router(
        slot7,
        0x08000,
        0x04000,
        0x00200,
        0x20000,
        0x00000,
        0x02000,
        n7_tx,
        Ingress(valid=link_4_7.valid, flit=link_4_7.data),
        Ingress(valid=link_8_7.valid, flit=link_8_7.data),
        Ingress(),
        Ingress(valid=link_6_7.valid, flit=link_6_7.data),
        link_7_4.ready,
        link_7_8.ready,
        0,
        link_7_6.ready,
    )
    slot8 = CalReg(domain, n7_plan.count, 26, 0x30)
    (
        r8_packet,
        r8_delivery,
        r8_fault,
        r8_inject,
        r8_push_north,
        r8_push_east,
        r8_push_south,
        r8_push_west,
        r8_pop_north,
        r8_pop_east,
        r8_pop_south,
        r8_pop_west,
    ) = Router(
        slot8,
        0x20000,
        0x10000,
        0x00800,
        0x00000,
        0x00000,
        0x08000,
        n8_tx,
        Ingress(valid=link_5_8.valid, flit=link_5_8.data),
        Ingress(),
        Ingress(),
        Ingress(valid=link_7_8.valid, flit=link_7_8.data),
        link_8_5.ready,
        0,
        0,
        link_8_7.ready,
    )
    raw_faults = ac.concat(
        r8_fault | n8_fault,
        r7_fault | n7_fault,
        r6_fault | n6_fault,
        r5_fault | n5_fault,
        r4_fault | n4_fault,
        r3_fault | n3_fault,
        r2_fault | n2_fault,
        r1_fault | n1_fault,
        r0_fault | n0_fault,
    )
    raw_sent = ac.concat(
        r8_push_west,
        r8_push_north,
        r7_push_east,
        r7_push_west,
        r7_push_north,
        r6_push_east,
        r6_push_north,
        r5_push_south,
        r5_push_west,
        r5_push_north,
        r4_push_south,
        r4_push_east,
        r4_push_west,
        r4_push_north,
        r3_push_south,
        r3_push_east,
        r3_push_north,
        r2_push_south,
        r2_push_west,
        r1_push_south,
        r1_push_east,
        r1_push_west,
        r0_push_south,
        r0_push_east,
    )
    raw_popped = ac.concat(
        r7_pop_east,
        r5_pop_south,
        r8_pop_west,
        r6_pop_east,
        r4_pop_south,
        r7_pop_west,
        r3_pop_south,
        r8_pop_north,
        r4_pop_east,
        r2_pop_south,
        r7_pop_north,
        r5_pop_west,
        r3_pop_east,
        r1_pop_south,
        r6_pop_north,
        r4_pop_west,
        r0_pop_south,
        r5_pop_north,
        r1_pop_east,
        r4_pop_north,
        r2_pop_west,
        r0_pop_east,
        r3_pop_north,
        r1_pop_west,
    )
    raw_landed = ac.concat(
        r8_delivery.valid,
        r7_delivery.valid,
        r6_delivery.valid,
        r5_delivery.valid,
        r4_delivery.valid,
        r3_delivery.valid,
        r2_delivery.valid,
        r1_delivery.valid,
        r0_delivery.valid,
    )
    raw_injected = ac.concat(
        r8_inject,
        r7_inject,
        r6_inject,
        r5_inject,
        r4_inject,
        r3_inject,
        r2_inject,
        r1_inject,
        r0_inject,
    )
    readable = ac.concat(
        link_8_7.valid,
        link_8_5.valid,
        link_7_8.valid,
        link_7_6.valid,
        link_7_4.valid,
        link_6_7.valid,
        link_6_3.valid,
        link_5_8.valid,
        link_5_4.valid,
        link_5_2.valid,
        link_4_7.valid,
        link_4_5.valid,
        link_4_3.valid,
        link_4_1.valid,
        link_3_6.valid,
        link_3_4.valid,
        link_3_0.valid,
        link_2_5.valid,
        link_2_1.valid,
        link_1_4.valid,
        link_1_2.valid,
        link_1_0.valid,
        link_0_3.valid,
        link_0_1.valid,
    )
    sent, popped, landed, injected, faults = ResolveReservations(
        history,
        raw_faults,
        raw_sent,
        raw_popped,
        raw_landed,
        raw_injected,
    )
    network = NetworkStatus(
        sent=sent,
        readable=readable,
        delivered=landed,
        injected=injected,
        faults=faults,
        empty=network_empty,
    )
    return (
        domain,
        network,
        n0_status,
        n1_status,
        n2_status,
        n3_status,
        n4_status,
        n5_status,
        n6_status,
        n7_status,
        n8_status,
    )
