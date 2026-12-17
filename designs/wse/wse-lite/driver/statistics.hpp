#pragma once

#include "checker.hpp"
#include <bit>
#include <iostream>

namespace fixture {
struct Statistics {
  Mask barrier = 0, prepare = 0, tx = 0, rx = 0, read = 0, written = 0;
  Mask tx_flits = 0, rx_flits = 0, hops = 0, reserved = 0, used = 0;
  Mask occupancy = 0, peak = 0, reduced = 0, added = 0;

  void network(const align::DomainStatus &domain,
               const mesh::NetworkStatus &net, const Image &image) {
    barrier += domain.phase.value() == 0;
    prepare += domain.phase.value() == 1;
    auto tick = domain.tick.value();
    if (domain.phase.value() == 2) {
      for (auto &table : image.windows) {
        auto it = table.upper_bound(tick);
        if (it != table.begin()) {
          --it;
          reserved += tick - it->first < it->second.duration;
        }
      }
    }
    unsigned active = 0;
    for (unsigned w = 0; w < (links + 63) / 64; ++w) {
      hops += std::popcount(net.sent.word(w));
      active += std::popcount(net.readable.word(w));
    }
    used += active + std::popcount(net.injected.value());
    occupancy += active;
    if (active)
      peak = std::max(peak, Mask{1});
  }
  void node(const node::NodeStatus &s, const Monitor &m, const Task &task,
            bool inject, bool sink) {
    if (s.compute.write_done.valid.value())
      added += s.compute.write_done.size.value();
    occupancy += m.tx_depth + (m.queued.size != 0);
    peak = std::max({peak, Mask{m.tx_depth}, Mask{m.queued.size != 0}});
    if (inject) {
      ++tx_flits;
      tx += transfer(task, m.injections, false).size;
    }
    if (s.read_done.valid.value()) {
      read += s.read_done.size.value();
      if (sink)
        reduced += s.read_done.size.value();
    }
    if (s.write_done.valid.value()) {
      written += s.write_done.size.value();
      if (m.writing.remote) {
        ++rx_flits;
        rx += s.write_done.size.value();
      }
    }
  }
  void report(unsigned opcode, unsigned epoch, Mask cycles) const {
    check(used <= reserved && tx + reduced == read && written >= rx,
          "inconsistent traffic counters");
    std::cout << "opcode," << opcode << ",epoch," << epoch << ",task_cycles,"
              << cycles << ",barrier_cycles," << barrier
              << ",preparation_cycles," << prepare << ",tx_bytes," << tx
              << ",tx_flits," << tx_flits << ",rx_bytes," << rx << ",rx_flits,"
              << rx_flits << ",reduce_bytes," << reduced << ",add_bytes,"
              << added << ",read_bytes," << read + 2 * added << ",write_bytes,"
              << written + added << ",link_flits," << hops
              << ",link_utilization," << double(hops) / (cycles * links)
              << ",fifo_avg,"
              << double(occupancy) / (cycles * (links + nodes * 2))
              << ",fifo_peak," << peak << ",reserved_slots," << reserved
              << ",used_slots," << used << ",idle_slots," << reserved - used
              << ",delivery_ratio," << (tx ? double(written) / tx : 0) << '\n';
  }
};
} // namespace fixture
