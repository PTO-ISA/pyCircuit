# ruff: noqa: N802
"""Route one reserved ingress to its outgoing links and local destination."""

import pycircuit as ac

from align import DomainStatus, Window
from config import ROUTE_BITS
from types import Flit, Ingress


@ac.module
def Router(
    domain: DomainStatus,
    window: Window,
    active: ac.u1,
    own_path: ac.bits[ROUTE_BITS],
    own_land: ac.bits[ROUTE_BITS],
    path_north: ac.bits[ROUTE_BITS],
    path_east: ac.bits[ROUTE_BITS],
    path_south: ac.bits[ROUTE_BITS],
    path_west: ac.bits[ROUTE_BITS],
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
        arrived = ac.concat(west.valid, south.valid, east.valid, north.valid)
        # No arbitration. Unused reservations are idle, conflicting arrivals fault.
        slot = ac.concat(arrived, active & window.ports[0:1] & local.valid)
        # With an empty slot the payload is unused and all strobes remain low.
        selected = (
            west
            if slot[4:5]
            else (
                south
                if slot[3:4]
                else (east if slot[2:3] else north if slot[1:2] else local)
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
        reserved = (
            active
            and (slot & ~window.ports) == 0
            and (slot & (slot - 1)) == 0
            and packet.source == window.source
            and packet.opcode == domain.opcode
            and (domain.tick - window.start) == packet.segment
        )
        own_path_marked = (packet.route & own_path) != 0
        own_land_marked = (packet.route & own_land) != 0
        granted = (
            selected.valid
            & reserved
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
