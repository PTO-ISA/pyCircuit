"""Independent Memory and Queue timing models used by raw Memory tests."""


def rows(kind, width, depth, scenario=None):
    """Small value/lifetime oracle; no DUT/runtime evaluator is called."""
    memory = [0] * depth
    q, idle, last, trace = [None, 0 if scenario else None], [0, 0], 0, []
    lanes = (width + 7) // 8

    def read(address):
        if kind == 0:
            return sum(
                (memory[address + lane] if address + lane < len(memory) else 0)
                << (8 * lane)
                for lane in range(2)
            )
        return memory[address] if address < len(memory) else 0

    def sample(
        clock,
        reset=0,
        ren0=1,
        ra0=2,
        ren1=1,
        ra1=1,
        write=0,
        wa=2,
        word=0x1ABC,
        strobe=None,
    ):
        nonlocal last
        if strobe is None:
            strobe = (1 << lanes) - 1
        expected = [read(ra0), 0] if kind == 0 else q.copy()
        trace.append(
            [
                clock,
                reset,
                ren0,
                ra0,
                ren1,
                ra1,
                write,
                wa,
                word,
                strobe,
                *(value or 0 for value in expected),
                *(int(value is not None) for value in expected),
            ]
        )
        if clock and not last:
            if reset:
                q[:] = [None, 0 if scenario else None]
                idle[:] = [0, 0]
            else:
                if kind:
                    for port, (enabled, address) in enumerate(
                        ((ren0, ra0), (ren1, ra1))
                    ):
                        if scenario and port == 1:
                            continue  # The single-port fixture's second output is constant zero.
                        if enabled:
                            q[port] = 0 if kind == 1 and port == 1 else read(address)
                            idle[port] = 0
                        elif q[port] is not None:
                            idle[port] += 1
                            if idle[port] == 2:
                                q[port] = None
                if write:
                    for lane in range(lanes):
                        if strobe & (1 << lane):
                            if kind == 0:
                                if wa + lane < len(memory):
                                    memory[wa + lane] = (word >> (8 * lane)) & 255
                            elif wa < len(memory):
                                mask = (255 << (8 * lane)) & ((1 << width) - 1)
                                memory[wa] = (memory[wa] & ~mask) | (word & mask)
        last = clock

    def edge(**pins):
        sample(1, **pins)
        sample(0, **pins)

    if scenario:
        # Historical reset: two asserted rising edges and one deasserted edge.
        pins = {
            "ren0": 0,
            "ra0": 0,
            "ren1": 0,
            "ra1": 0,
            "write": 0,
            "wa": 0,
            "word": 0,
            "strobe": 0,
        }
        sample(0, reset=1, **pins)
        edge(reset=1, **pins)
        edge(reset=1, **pins)
        edge(**pins)
        if scenario == "read-during-write":
            pins.update(write=1, word=0x11111111, strobe=(1 << lanes) - 1)
            edge(**pins)
            pins.update(ren0=1, word=0x22222222)
            edge(**pins)
            assert trace[-1][-4:] == [0x11111111, 0, 1, 1]
            pins.update(write=0, strobe=0)
            edge(**pins)
            assert trace[-1][-4:] == [0x22222222, 0, 1, 1]
        elif scenario == "initialized-zero":
            pins.update(ren0=1, ra0=1)
            edge(**pins)
            assert trace[-1][-4:] == [0, 0, 1, 1]
            pins.update(ra0=3)
            edge(**pins)
            assert trace[-1][-4:] == [0, 0, 1, 1]
            assert all(
                row[6] == 0 for row in trace
            ), "init-zero scenario must not write"
        else:
            raise AssertionError("unknown historical memory oracle")
        return trace

    sample(0, reset=1)
    edge(reset=1)
    edge(write=1, strobe=1)
    sample(1, write=0)
    sample(1, write=1, word=0)  # held high cannot write or age Q
    sample(0, write=0)
    edge(write=1, strobe=2)
    edge()
    edge(ren0=0)
    edge(ren0=0)
    edge(ra1=2)
    edge(reset=1, write=1, word=0)
    edge()
    edge(ra0=3)
    if kind == 0:
        edge(write=1, wa=4, ra0=4, word=0xA5BC)
        edge(ra0=4)
        edge(ra0=3)
        edge(ra0=5)
    else:
        edge(ra0=1, ra1=0)
    return trace


def protocol_rows(mode):
    """Independent queue/deadline/RAM scoreboard; captures old data at acceptance."""
    from collections import deque

    shared = mode in (5, 6)
    queued = mode in (3, 4, 6)
    packet_bits = 28 if mode in (3, 5, 6) else 29
    latency = 1 if mode in (0, 5, 6) else 3
    capacity = 2 if shared else 4 if mode in (2, 4) else 1
    queues = [deque(), deque()]
    responses = [deque(), deque()]
    memory = [0] * 16
    flight = None
    epoch, last = -2, 0
    trace, events = [], {
        "accepted": [],
        "enqueued": [],
        "delivered": [],
        "cancelled": [],
    }
    fault_rows = {}
    empty = (0, 0, 0, 0)

    def pack(packet):
        address, write, data, tag = packet
        return (
            (address << (25 if packet_bits == 29 else 24))
            | ((write << 24) if packet_bits == 29 else 0)
            | (data << 8)
            | tag
        )

    def row(clock, reset=0, v0=0, p0=empty, t0=1, v1=0, p1=empty, t1=1):
        nonlocal epoch, last, flight
        valid, packets, take = [v0, v1], [p0, p1], [t0, t1]
        heads = (
            [queues[i][0] if queues[i] else empty for i in range(2)]
            if queued
            else packets
        )
        available = [bool(q) for q in queues] if queued else valid
        idle = flight is None
        ready = (
            [idle and available[0], idle and not available[0]]
            if shared
            else [idle, False]
        )
        accepted = [bool(ready[i] and available[i]) for i in range(2)]
        out_valid = [bool(q) for q in responses]
        enqueued = [False, False]
        if flight is not None and epoch >= flight["due"]:
            end = flight["endpoint"]
            enqueued[end] = len(responses[end]) < capacity
        in_ready = [len(q) < 4 for q in queues] if queued else ready
        payloads = [pack(q[0]) if q else 0 for q in responses]
        flags = (
            [*in_ready, *out_valid, *accepted, *enqueued]
            if shared
            else [in_ready[0], out_valid[0], accepted[0], enqueued[0]]
        )
        flag_bits = 0
        for flag in flags:
            flag_bits = (flag_bits << 1) | int(flag)
        if shared:
            expected = (flag_bits << 56) | (payloads[0] << 28) | payloads[1]
            mask = (255 << 56) | (((1 << 28) - 1) << 28 if out_valid[0] else 0)
            mask |= (1 << 28) - 1 if out_valid[1] else 0
        else:
            expected = (flag_bits << packet_bits) | payloads[0]
            mask = (15 << packet_bits) | ((1 << packet_bits) - 1 if out_valid[0] else 0)
        trace.append([clock, reset, v0, pack(p0), t0, v1, pack(p1), t1, expected, mask])
        if clock and not last:
            if not reset:
                if any(accepted):
                    endpoint = accepted.index(True)
                    address = heads[endpoint][0]
                    fault_rows.setdefault(
                        "accept", [len(trace) - 1, address, memory[address]]
                    )
                    endpoint = accepted.index(True)
                    if (shared and endpoint == 0) or (
                        packet_bits == 29 and heads[endpoint][1]
                    ):
                        fault_rows.setdefault(
                            "first-write", [len(trace) - 1, address, memory[address]]
                        )
                if flight is not None and epoch == flight["due"] - latency + 1:
                    address = flight["response"][0]
                    fault_rows.setdefault(
                        "capture", [len(trace) - 1, address, memory[address]]
                    )
                if any(enqueued):
                    address = flight["response"][0]
                    fault_rows.setdefault(
                        "release", [len(trace) - 1, address, memory[address]]
                    )
            if reset:
                if flight is not None:
                    events["cancelled"].append(flight["response"][3])
                for queue in responses:
                    events["cancelled"].extend(packet[3] for packet in queue)
                for queue in queues + responses:
                    queue.clear()
                flight = None  # Current reset cancels transactions, retaining RAM.
            else:
                old_flight = flight
                for endpoint in range(2 if shared else 1):
                    if out_valid[endpoint] and take[endpoint]:
                        delivered = responses[endpoint].popleft()
                        events["delivered"].append([epoch, endpoint, list(delivered)])
                    if enqueued[endpoint]:
                        responses[endpoint].append(old_flight["response"])
                        events["enqueued"].append(
                            [epoch, endpoint, list(old_flight["response"])]
                        )
                        flight = None
                assert sum(accepted) <= 1
                for endpoint in range(2 if shared else 1):
                    if accepted[endpoint]:
                        request = heads[endpoint]
                        address, write, data, tag = request
                        write = (
                            (endpoint == 0)
                            if shared
                            else bool(write) if packet_bits == 29 else False
                        )
                        response = (address, int(write), memory[address], tag)
                        if write:
                            memory[address] = data
                        flight = {
                            "endpoint": endpoint,
                            "response": response,
                            "due": epoch + latency,
                        }
                        events["accepted"].append([epoch, endpoint, list(request)])
                        if queued:
                            queues[endpoint].popleft()
                    if queued and valid[endpoint] and in_ready[endpoint]:
                        queues[endpoint].append(packets[endpoint])
            epoch += 1
        last = clock

    def tick(**pins):
        row(1, **pins)
        row(0, **pins)

    row(0, reset=1)
    tick(reset=1)
    tick(reset=1)
    if mode == 3:
        # Original queued-controller schedule, including exact acceptance and
        # enqueue boundaries.
        tick(v0=1, p0=(2, 0, 0, 1))
        tick(v0=1, p0=(7, 0, 0, 2))
        for _ in range(10):
            tick()
        assert [e[0] for e in events["accepted"]] == [1, 5]
        assert [e[0] for e in events["enqueued"]] == [4, 8]
        assert [e[0] for e in events["delivered"]] == [5, 9]
        assert [e[2][2:] for e in events["delivered"]] == [[0, 1], [0, 2]]
    elif mode == 6:
        # Same three original transactions; second writer queues as A is accepted.
        tick(v0=1, p0=(3, 1, 42, 1), v1=1, p1=(3, 0, 0, 3))
        tick(v0=1, p0=(3, 1, 99, 2))
        for _ in range(10):
            tick()
        assert [e[2][2:] for e in events["delivered"]] == [[0, 1], [42, 2], [99, 3]]

    def feed(
        pending,
        cycles,
        writer_start=0,
        take_writer=lambda n: 1,
        take_reader=lambda n: 1,
    ):
        positions = [0, 0]
        for cycle in range(cycles):
            available = [
                positions[i] < len(pending[i]) and (i != 0 or cycle >= writer_start)
                for i in range(2)
            ]
            pins = {"t0": int(take_writer(cycle)), "t1": int(take_reader(cycle))}
            for endpoint in range(2 if shared else 1):
                packet = (
                    pending[endpoint][positions[endpoint]]
                    if available[endpoint]
                    else empty
                )
                ready = len(queues[endpoint]) < 4 if queued else flight is None
                if shared and not queued:
                    ready = ready and (endpoint == 0 or not available[0])
                pins["v" + str(endpoint)] = int(available[endpoint])
                pins["p" + str(endpoint)] = packet
                if available[endpoint] and ready:
                    positions[endpoint] += 1
            if cycle == 3:
                row(1, **pins)
                row(1, **pins)  # Held high does not commit again.
                row(0, **pins)
            else:
                tick(**pins)
            if cycle == 27:
                row(0, **pins)  # Held low does not advance service deadlines.
        assert positions == [len(p) for p in pending]
        assert flight is None and all(not q for q in queues + responses)

    if shared:
        # Reader response queue fills, then a higher-priority writer arrives.
        # Its empty response queue must not release the saved reader transaction.
        feed(
            [[(5, 1, 0x6543, 11)], [(3, 0, 0, tag) for tag in (8, 9, 10)]],
            35,
            writer_start=8,
            take_reader=lambda n: n >= 15,
        )
    # Saturation, long stalls beyond RAM Q lifetime, and complete packet metadata.
    pending = [
        [(n % 5, int(n % 3 != 0), (n * 997 + 37) & 65535, 16 + n) for n in range(12)],
        [(n % 5, 0, 0, 64 + n) for n in range(7)] if shared else [],
    ]
    feed(
        pending,
        110,
        take_writer=lambda n: n >= 25 and n % 5 != 0,
        take_reader=lambda n: n % 7 != 0,
    )
    for _ in range(10):
        tick()
    if mode == 3:
        assert (
            memory == [0] * 16
        ), "the read-only controller never writes request.data into RAM"
    # Reset cancels a response after its RAM write has already committed.
    # It does not roll that earlier write back or clear the current RAM policy.
    tick(v0=1, p0=(9, 1, 0x4321, 90), t0=0, t1=0)
    if queued:
        tick(t0=0, t1=0)
    tick(reset=1, t0=0, t1=0)
    if shared:
        tick(v1=1, p1=(9, 0, 0, 91))
    else:
        tick(v0=1, p0=(9, 0, 0, 91))
    for _ in range(15):
        tick()
    assert events["cancelled"] == [90]
    assert events["delivered"][-1][2][2:] == [0 if mode == 3 else 0x4321, 91]
    assert flight is None and all(not q for q in queues + responses)
    accepted_tags = sorted(
        e[2][3] for e in events["accepted"] if e[2][3] not in events["cancelled"]
    )
    delivered_tags = sorted(e[2][3] for e in events["delivered"])
    assert accepted_tags == delivered_tags and len(set(delivered_tags)) == len(
        delivered_tags
    )
    if "first-write" in fault_rows:
        fault_rows["accept"] = fault_rows.pop("first-write")
    assert set(fault_rows) == {"accept", "capture", "release"}
    return trace, events, fault_rows
