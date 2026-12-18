# ruff: noqa: F821, F823, F841, N802
"""One mesh tile: a local calendar register, router and node instance."""

import pycircuit as ac

from align import CalendarCommand, DomainStatus
from calendar import CalReg
from config import NODES, ROUTE_BITS
from node import Node, NodeStatus
from router import Router
from types import Flit, Ingress, TaskRequest


@ac.module
def Tile(
    command: CalendarCommand,
    write: ac.u1,
    domain: DomainStatus,
    faults: ac.bits[NODES],
    task: TaskRequest,
    own_id: ac.u6,
    own_bit: ac.bits[NODES],
    own_path: ac.bits[ROUTE_BITS],
    own_land: ac.bits[ROUTE_BITS],
    path_north: ac.bits[ROUTE_BITS],
    path_east: ac.bits[ROUTE_BITS],
    path_south: ac.bits[ROUTE_BITS],
    path_west: ac.bits[ROUTE_BITS],
    north: Ingress,
    east: Ingress,
    south: Ingress,
    west: Ingress,
    space_north: ac.u1,
    space_east: ac.u1,
    space_south: ac.u1,
    space_west: ac.u1,
) -> tuple[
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
    NodeStatus,
    ac.u1,
    ac.u1,
]:
    healthy = faults == 0
    injected = inject & healthy
    landed = delivery.valid & healthy
    own_tx, own_status, own_report, own_fault = Node(
        task,
        domain,
        own_id,
        own_bit,
        injected,
        delivery,
        landed,
        faults,
        0xAAAAAAAAAAAAAAAAAAAA,
    )
    window, active = CalReg(command, write, own_id, domain)
    (
        packet,
        delivery,
        router_fault,
        inject,
        push_north,
        push_east,
        push_south,
        push_west,
        pop_north,
        pop_east,
        pop_south,
        pop_west,
        # Port order is north, east, south, west.
    ) = Router(
        domain,
        window,
        active,
        own_path,
        own_land,
        path_north,
        path_east,
        path_south,
        path_west,
        own_tx,
        north,
        east,
        south,
        west,
        space_north,
        space_east,
        space_south,
        space_west,
    )
    return (
        packet,
        delivery,
        router_fault,
        inject,
        push_north,
        push_east,
        push_south,
        push_west,
        pop_north,
        pop_east,
        pop_south,
        pop_west,
        own_status,
        own_report,
        own_fault,
    )
