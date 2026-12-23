"""Each corner of the 2×2 mesh has one horizontal and one vertical neighbor."""

# ruff: noqa: F823, N802 -- captured state and WSE module names.
import pycircuit as ac


@ac.struct
class Tile:
    x: ac.u1
    y: ac.u1
    dst: ac.u19
    data: ac.bits[128]
    length: ac.u5
    counter: ac.u2


@ac.module
def Link():
    fifo = ac.queue[Tile](depth=2, ready_policy="local_occupancy")

    @ac.method
    def send(packet: Tile) -> None:
        fifo.push(packet)

    @ac.method
    def receive() -> Tile:
        return fifo.pop()


# ndf: implements=WSE-SPEC-007
@ac.module
def Router(
    loading: ac.u1,
    x: ac.u1,
    y: ac.u1,
    local_in: Link,
    local_out: Link,
    x_in: Link,
    x_out: Link,
    y_in: Link,
    y_out: Link,
):
    port: ac.u2 = 0

    # Advance even when the selected input is empty or its output is full.
    @ac.rule(guard=lambda: ~loading)
    def rotate() -> None:
        port = 0 if port == 2 else port + 1

    @ac.rule(guard=lambda: ~loading)
    def transfer() -> None:
        if port == 0:
            packet = local_in.receive()
        elif port == 1:
            packet = x_in.receive()
        else:
            packet = y_in.receive()

        if packet.x != x:
            x_out.send(packet)
        elif packet.y != y:
            y_out.send(packet)
        else:
            local_out.send(packet)
