// Observe the external Rule and both queues between Work and Xfer. The driver
// log independently checks the values visible at the start of each cycle.
#include "sources/example_queue_rule_pipeline/bench/QueueRulePipelineSystem.hpp"

#include <cstdio>

using Model = example_queue_rule_pipeline::bench::QueueRulePipelineSystem;

int main() {
  Model dut;
  auto &pipe = dut.child_pipeline;
  auto &in = pipe.queue_ingress;
  auto &out = pipe.queue_egress;
  unsigned sent = 0, moved = 0, received = 0;
  constexpr unsigned sums[] = {0, 12, 25, 39, 54};

  auto committed = [&](unsigned cycle) {
    return dut.state_cycle.value() == cycle &&
           dut.state_sent.value() == sent &&
           dut.state_received.value() == received &&
           pipe.state_transferred.value() == moved &&
           pipe.child_accumulator.state_total.value() == sums[moved] &&
           in.size() == sent - moved && out.size() == moved - received &&
           in.valid() == (sent != moved) && out.valid() == (moved != received) &&
           (!in.valid() || (in.front().tag.value() == moved &&
                            in.front().value.value() == moved + 10)) &&
           (!out.valid() || (out.front().tag.value() == received &&
                             out.front().value.value() == sums[received + 1]));
  };

  for (unsigned c = 0; c < 12; ++c) {
    const bool push = c == 0 || c == 1 || c == 6 || c == 7;
    const bool transfer = c == 1 || c == 6 || c == 7 || c == 8;
    const bool pop = c >= 6 && c <= 9;
    // Abort the full replacement once. A retry must still see both old
    // heads, admit exactly the same actions, and publish them just once.
    for (unsigned attempt = 0; ; ++attempt) {
      dut.Work();
      if (!dut.CanXfer() || !committed(c))
        return 1;
      const auto &a = pipe.req_ingress;
      const auto &b = pipe.req_egress;
      std::printf("c=%u attempt=%u sent=%u moved=%u received=%u "
                  "ingress=%zu push=%d pop=%d egress=%zu push=%d pop=%d\n",
                  c, attempt, sent, moved, received, in.size(), a.push(), a.pop,
                  out.size(), b.push(), b.pop);
      if (a.push() != push || a.pop != transfer || b.push() != transfer ||
          b.pop != pop || dut.fire_produce != (push || sent == 4) ||
          pipe.fire_transfer != transfer || dut.fire_consume != pop)
        return 2;
      if (c != 6 || attempt)
        break;
      dut.Discard();
      if (!committed(c) || a.push() || a.pop || b.push() || b.pop)
        return 3;
    }
    dut.Xfer();
    sent += push;
    moved += transfer;
    received += pop;
    if (!committed(c + 1))
      return 4;
  }
  dut.Reset();
  sent = moved = received = 0;
  return committed(0) ? 0 : 5;
}
