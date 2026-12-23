"""Five-port XY router with a fixed input rotation and atomic Tile transfers."""

# ruff: noqa: F823, N802 -- captured state and WSE module names.
import pycircuit as ac


@ac.struct
class Tile:
    x: ac.u2
    y: ac.u2
    dst: ac.u27
    data: ac.bits[8192]
    length: ac.u11
    counter: ac.u2


@ac.module
def LocalFIFO():
    fifo = ac.queue[Tile](depth=2, ready_policy="local_occupancy")

    @ac.method
    def send(packet: Tile) -> None:
        fifo.push(packet)

    @ac.method
    def receive() -> Tile:
        return fifo.pop()


@ac.module
def Link():
    # Reserve one of two slots on send. Only the newest Tile can be in flight.
    fifo = ac.queue[Tile](depth=2, ready_policy="local_occupancy")
    head: ac.u1 = 0
    tail: ac.u1 = 0
    # A tail change starts a new countdown, including on back-to-back sends.
    extra: ac.u11 = 0
    seen: ac.u1 = 0
    countdown: ac.u11 = 0
    remaining = extra if tail != seen else countdown
    busy = remaining != 0

    @ac.method(guard=lambda packet: ~busy)
    def send(packet: Tile) -> None:
        fifo.push(packet)
        tail = ~tail
        # The send cycle carries the first 64 bytes.
        extra = (packet.length - 1) >> 6

    @ac.rule
    def advance() -> None:
        seen = tail
        countdown = remaining - 1 if busy else 0

    # While busy, equal indices mean an older, complete Tile precedes this one.
    @ac.method(guard=lambda: ~busy | (head == tail))
    def receive() -> Tile:
        head = ~head
        return fifo.pop()


# ndf: implements=WSE-SPEC-007
@ac.module
def Router(
    loading: ac.u1,
    x: ac.u2,
    y: ac.u2,
    local_in: LocalFIFO,
    local_out: LocalFIFO,
    north_in: Link,
    north_out: Link,
    south_in: Link,
    south_out: Link,
    east_in: Link,
    east_out: Link,
    west_in: Link,
    west_out: Link,
):
    port: ac.u3 = 0

    # Advance even when the selected input is empty or its output is full.
    @ac.rule(guard=lambda: ~loading)
    def rotate() -> None:
        port = 0 if port == 4 else port + 1

    @ac.rule(guard=lambda: ~loading)
    def transfer() -> None:
        if port == 0:
            packet = local_in.receive()
        elif port == 1:
            packet = north_in.receive()
        elif port == 2:
            packet = south_in.receive()
        elif port == 3:
            packet = east_in.receive()
        else:
            packet = west_in.receive()

        if packet.x > x:
            east_out.send(packet)
        elif packet.x < x:
            west_out.send(packet)
        elif packet.y > y:
            south_out.send(packet)
        elif packet.y < y:
            north_out.send(packet)
        else:
            local_out.send(packet)
