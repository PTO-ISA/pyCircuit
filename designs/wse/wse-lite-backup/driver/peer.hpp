#pragma once
#include "workload.hpp"
#include <deque>

namespace wse {
// In Core-only runs the network sink accepts every request. Return one
// synthetic GET beat or PUT ACK per cycle without simulating any other Core.
class Peer {
  std::deque<pgas::Packet> pending;
  unsigned offset = 0;

public:
  void accept(const pgas::Injection &tx) {
    if (tx.req_valid.value() &&
        (!tx.request.kind.value() || tx.request.last.value()))
      pending.push_back(tx.request);
  }

  pgas::Network next() {
    using gfsim::Bits;
    pgas::Network net{};
    net.req_take = Bits<1>{1};
    if (pending.empty())
      return net;
    auto &request = pending.front();
    auto &reply = net.sent.packet;
    net.sent.port = Bits<3>{5};
    reply.source = request.dest;
    reply.dest = request.source;
    reply.slot = request.slot;
    bool put = request.kind.value() == 1;
    reply.kind = Bits<2>{put ? 3u : 2u};
    if (!put) {
      auto bytes = std::min(payload, unsigned(request.length.value()));
      reply.addr = Bits<32>{offset};
      reply.length = Bits<32>{bytes};
      request.length = Bits<32>{request.length.value() - bytes};
      offset += bytes;
    }
    if (put || !request.length.value()) {
      reply.last = Bits<1>{1};
      offset = 0;
      pending.pop_front();
    }
    return net;
  }
};
} // namespace wse
