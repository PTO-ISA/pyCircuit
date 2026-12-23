#include "component.hpp"
#include <algorithm>

int main(int argc, char **argv) {
  require(argc == 1 || (argc == 2 && std::string(argv[1]) == "--long"),
          "usage: node-driver [--long]");
  const unsigned bytes = argc == 2 ? 100 * 1024 * 1024 : 52 * 65536 + 17;
  const unsigned count = (bytes + 51) / 52;
  Component sim;
  auto &pins = sim.pins;
  align::DomainStatus domain{};
  domain.opcode = Bits<3>{1};
  domain.members = Bits<40>{3};
  pins.domain = decltype(pins.domain)::known(domain);
  pins.own_id = known<6>(1);
  pins.own_bit = known<40>(2);
  pins.tx_take = known<1>(0);
  pins.rx_take = known<1>(0);
  pins.faults = known<40>(0);
  pins.path_mask = decltype(pins.path_mask)::known({});
  pins.delivery = decltype(pins.delivery)::known({});
  pins.request = decltype(pins.request)::known({});
  pe::SyncCommand ctrl{};
  ctrl.kind = Bits<3>{5};
  pins.ctrl = decltype(pins.ctrl)::known(ctrl);
  sim.reset();

  types::TaskRequest task{};
  task.valid = Bits<1>{1};
  task.opcode = Bits<3>{1};
  task.route = Bits<80>{11};
  task.row_count = Bits<32>{1};
  task.row_bytes = task.src_stride = task.dst_stride = Bits<32>{bytes};
  task.rx_capacity = task.expected_total = task.expected_bytes =
      Bits<32>{bytes};
  pins.request = decltype(pins.request)::known(task);
  sim.cycle();
  pins.request = decltype(pins.request)::known({});
  ctrl.kind = Bits<3>{6};
  pins.ctrl = decltype(pins.ctrl)::known(ctrl);
  domain.seen = domain.members;
  pins.domain = decltype(pins.domain)::known(domain);
  sim.cycle();
  domain.pyc_72656c65617365 = Bits<1>{1};
  domain.phase = Bits<3>{1};
  pins.domain = decltype(pins.domain)::known(domain);
  for (unsigned i = 0; i < 9; ++i)
    sim.cycle();
  domain.phase = Bits<3>{2};
  pins.domain = decltype(pins.domain)::known(domain);

  // Full duplex. The peer replays segment zero once before continuing.
  types::Ingress delivery{};
  delivery.valid = Bits<1>{1};
  delivery.flit.opcode = Bits<3>{1};
  delivery.flit.epoch = Bits<8>{1};
  delivery.flit.route = Bits<80>{14};
  unsigned writes = 0;
  for (unsigned i = 0; i < count + 6; ++i) {
    unsigned peer = i ? i - 1 : 0;
    if (peer < count) {
      delivery.flit.segment = Bits<32>{peer};
      delivery.flit.dst_addr = Bits<32>{peer * 52};
      delivery.flit.effective_bytes = Bits<6>{std::min(52u, bytes - peer * 52)};
    }
    pins.delivery = decltype(pins.delivery)::known(
        peer < count ? delivery : types::Ingress{});
    pins.tx_take = known<1>(i < count);
    pins.rx_take = known<1>(peer < count);
    auto out = sim.cycle();
    require(out.result_3.isFullyKnown() && !out.result_3.value().value(),
            "node fault");
    require(out.result_0.isFullyKnown() && out.result_1.isFullyKnown(),
            "unknown status");
    auto tx = out.result_0.value();
    auto status = out.result_1.value();
    require(tx.valid.value() == (i < count),
            "stream bubble or extra injection");
    if (i < count)
      require(
          tx.flit.segment.value() == i && tx.flit.dst_addr.value() == i * 52 &&
              tx.flit.effective_bytes.value() == std::min(52u, bytes - i * 52),
          "incorrect segment");
    if (status.write_done.valid.value()) {
      require(status.write_done.addr.value() == writes,
              "duplicate or missing write");
      writes += status.write_done.size.value();
    }
    if (status.done.value())
      require(status.rx_bytes.value() == bytes && writes == bytes &&
                  status.tx_sent.value() == count,
              "premature completion");
    if (i == count + 5)
      require(status.done.value(), "stream never drained");
  }

  // No new write for a replay after completion. A stale epoch is still illegal.
  pins.delivery = decltype(pins.delivery)::known(delivery);
  pins.rx_take = known<1>(1);
  sim.cycle();
  delivery.flit.epoch = Bits<8>{2};
  pins.delivery = decltype(pins.delivery)::known(delivery);
  auto duplicate = sim.cycle();
  require(!duplicate.result_3.value().value() &&
              !duplicate.result_1.value().write_req.valid.value(),
          "late replay not discarded");
  pins.delivery = decltype(pins.delivery)::known({});
  pins.rx_take = known<1>(0);
  auto stale = sim.cycle();
  require(stale.result_3.value().value() &&
              stale.result_1.value().problem.value() == 3,
          "wrong epoch accepted");
  std::cout << "PASS ordered full duplex, bytes=" << bytes << " flits=" << count
            << " per direction, replay deduplication and epoch check\n";
}
