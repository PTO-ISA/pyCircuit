#pragma once

#include "workload.hpp"

namespace wse {

struct Transfer {
  unsigned address = 0, size = 0;
  bool remote = false;
  void verify(const types::Access &actual, const char *message) const {
    check(actual.valid.value() == (size != 0) &&
              (!size ||
               (actual.addr.value() == address && actual.size.value() == size)),
          message);
  }
};

// Observe allocation and issue pulses. These expected addresses never feed the
// DUT.
struct DescriptorMonitor {
  dma::Command command{};
  Mask start = 0;
  unsigned issued = 0;
  bool complete = false;
  void submitted(const dma::Command &cmd, Mask cycle) {
    check(!start || complete, "overwritten live descriptor");
    command = cmd;
    start = cycle;
    issued = 0;
    complete = false;
  }
  void observe(const types::DmaRow &row) {
    auto &d = command.desc;
    Mask src = d.src.value() + issued * d.src_stride.value();
    Mask dst = d.dst.value() + issued * d.dst_stride.value();
    bool put = command.kind.value() == Put;
    check(start && !complete && issued < d.rows.value() &&
              row.kind.value() == command.kind.value() &&
              row.length == d.length && row.peer == d.peer &&
              row.local_addr.value() == (put ? src : dst) &&
              row.remote_addr.value() == (put ? dst : src),
          "issued DMA row disagrees with submitted descriptor");
    ++issued;
  }
  void finish(const dma::Completion &event) {
    const auto &d = command.desc;
    check(start && !complete && event.event_id == d.event_id &&
              issued == d.rows.value(),
          "unexpected DMA completion");
    check(event.notify == d.notify &&
              (!event.notify.value() ||
               (event.offset == d.offset && event.value == d.value)),
          "unexpected DMA notification");
    complete = true;
  }
};

// Match every ejection to its source and DMA slot, then check the
// destination memory commit on the next cycle.
struct PgasMonitor {
  struct Transaction {
    bool put = false, requested = false, ack = false;
    unsigned peer = 0, base = 0, remote = 0, bytes = 0, delivered = 0,
             committed = 0;
  };
  std::array<Transaction, nodes * tags> transfers{};
  std::array<Transfer, nodes> writing{};
  std::array<unsigned, nodes> origins{};

  // Compare actual directional grants with the XY paths implied by the
  // submitted rows. Request and response traffic have independent counts.
  std::array<std::array<std::int64_t, 8>, nodes> balance{};
  void expect(unsigned from, unsigned to, bool response, Mask flits) {
    while (from != to) {
      unsigned dir = from % cols < to % cols   ? 2
                     : from % cols > to % cols ? 4
                     : from < to               ? 3
                                               : 1;
      balance[from][dir - 1 + 4 * response] += flits;
      from = dir == 1   ? from - cols
             : dir == 2 ? from + 1
             : dir == 3 ? from + cols
                        : from - 1;
    }
  }
  void hop(unsigned n, unsigned dir, bool response) {
    auto &available = balance[n][dir - 1 + 4 * response];
    check(available > 0, "unexpected PGAS hop");
    --available;
  }
  void verify_paths() const {
    for (const auto &row : balance)
      for (auto value : row)
        check(!value, "missing PGAS hop");
  }
  void issue(unsigned n, bool put, unsigned peer, unsigned local,
             unsigned remote, unsigned bytes, unsigned slot) {
    auto &t = transfers[n * tags + slot];
    check(!t.bytes, "PGAS slot still in use");
    Mask data = 1 + (bytes - 1) / payload;
    expect(n, peer, false, put ? data : 1);
    expect(peer, n, true, put ? 1 : data);
    t = {put, false, false, peer, put ? remote : local, remote, bytes};
  }

  void observe(unsigned n, const pgas::PgasStatus &pg) {
    for (unsigned i = 0; i < tags; ++i) {
      auto &t = transfers[n * tags + i];
      if (!t.bytes || (pg.outstanding.value() & bit(i)))
        continue;
      check(t.bytes == t.committed && (!t.put || t.ack),
            "PGAS released before completion");
      t = {};
    }
    auto &w = writing[n];
    (w.remote ? w : Transfer{}).verify(pg.put_done, "PUT remote commit");
    (!w.remote ? w : Transfer{}).verify(pg.get_done, "GET local commit");
    if (w.size) {
      transfers[origins[n]].committed += w.size;
      w = {};
    }
    if (pg.sent.port.value() != 5)
      return;
    const auto &packet = pg.sent.packet;
    unsigned source = packet.source.value(), kind = packet.kind.value();
    check(source < nodes && source != n, "bad PGAS origin");
    unsigned owner = (kind < 2 ? source : n) * tags + packet.slot.value();
    auto &x = transfers[owner];
    check(x.bytes && x.peer == (kind < 2 ? n : source) &&
              x.put == bool(kind & 1),
          "unexpected PGAS peer or operation");
    if (kind == 0) {
      check(!x.requested && packet.addr.value() == x.remote &&
                packet.length.value() == x.bytes,
            "invalid GET request");
      x.requested = true;
    } else if (kind == 3) {
      check(!x.ack && x.committed == x.bytes,
            "early or duplicate PUT acknowledgement");
      x.ack = true;
    } else {
      unsigned size = std::min(payload, x.bytes - x.delivered);
      check((x.put || x.requested) && size && packet.length.value() == size &&
                packet.addr.value() == (x.put ? x.base : 0) + x.delivered &&
                packet.last.value() == (x.delivered + size == x.bytes),
            "invalid PGAS data beat");
      w = {x.base + x.delivered, size, x.put};
      origins[n] = owner;
      x.delivered += size;
    }
  }
};

} // namespace wse
