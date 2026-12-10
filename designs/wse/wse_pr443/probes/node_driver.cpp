#include "pycircuit_system.hpp"
#include <iostream>
#include <stdexcept>

template <unsigned W> auto known(unsigned value) {
  return gfsim::wire<gfsim::Bits<W>>::known(gfsim::Bits<W>{value});
}
void require(bool condition, const char *message) {
  if (!condition) throw std::runtime_error(message);
}
int main() {
  pyc_dut dut;
  dut.system().Build(); dut.system().Reset();
  pyc_dut::Inputs pins{};
  pins.request = decltype(pins.request)::known(mesh::TaskRequest{});
  pins.domain = decltype(pins.domain)::known(align::DomainStatus{});
  pins.delivery = decltype(pins.delivery)::known(mesh::Ingress{});
  pins.own_id = known<4>(1); pins.own_bit = known<9>(2);
  pins.tx_take = known<1>(0); pins.rx_take = known<1>(0);
  pins.faults = known<9>(0); pins.expected_remote = known<8>(4);
  pins.read_index = known<5>(3);
  auto edge = [&](bool high) {
    pins.pyc_7079635f636c6b = known<1>(high); dut.drive(pins);
    require(dut.system().Step() == gfsim::SimStepResult::Running, "sampling failure");
  };
  auto cycle = [&] { edge(false); edge(true); };
  pins.pyc_7079635f727374 = known<1>(1); cycle();
  pins.pyc_7079635f727374 = known<1>(0);
  mesh::TaskRequest request{};
  request.valid = gfsim::Bits<1>{1}; request.opcode = gfsim::Bits<3>{1};
  request.word_bytes = gfsim::Bits<3>{4};
  request.rx_capacity = gfsim::Bits<6>{32};
  request.expected_bytes = gfsim::Bits<8>{4};
  pins.request = decltype(pins.request)::known(request); cycle();
  pins.request = decltype(pins.request)::known(mesh::TaskRequest{});
  align::DomainStatus domain{};
  domain.seen = gfsim::Bits<9>{511};
  pins.domain = decltype(pins.domain)::known(domain); cycle();
  domain.pyc_72656c65617365 = gfsim::Bits<1>{1}; domain.phase = gfsim::Bits<3>{1};
  pins.domain = decltype(pins.domain)::known(domain);
  for (unsigned i = 0; i < 5; ++i) cycle();
  edge(false);
  require(dut.sample().result_1.value().rx_posted.value() == 1, "RX not posted");
  require(dut.sample().result_1.value().done.value() == 0, "done before payload");
  edge(true);
  mesh::Ingress delivery{};
  delivery.valid = gfsim::Bits<1>{1};
  delivery.flit.opcode = gfsim::Bits<3>{1};
  delivery.flit.epoch = gfsim::Bits<16>{1};
  delivery.flit.source = gfsim::Bits<4>{0};
  delivery.flit.segment = gfsim::Bits<2>{0};
  delivery.flit.dst_word = gfsim::Bits<5>{3};
  delivery.flit.effective_bytes = gfsim::Bits<3>{4};
  delivery.flit.data = gfsim::Bits<32>{0x76543210};
  pins.delivery = decltype(pins.delivery)::known(delivery);
  pins.rx_take = known<1>(1);
  // Identical copies delivered both before and after local done. The original
  // Node is the DUT; this component test drives its documented protocol inputs.
  for (unsigned copy = 0; copy < 4; ++copy) {
    edge(false);
    const auto out = dut.sample();
    require(out.result_1.isFullyKnown(), "unknown receiver status");
    require(out.result_3.isFullyKnown() && out.result_3.value().value() == 0,
            "duplicate rejected as receive fault");
    if (copy != 0) {
      require(out.result_1.value().rx_bytes.value() == 4, "duplicate counted twice");
      require(out.result_1.value().read_data.value() == 0x76543210,
              "receive word missing");
    }
    edge(true);
  }
  pins.delivery = decltype(pins.delivery)::known(mesh::Ingress{});
  pins.rx_take = known<1>(0); edge(false);
  require(dut.sample().result_1.value().done.value() == 1, "receiver did not complete");
  delivery.flit.data = gfsim::Bits<32>{0xDEADBEEF};
  pins.delivery = decltype(pins.delivery)::known(delivery);
  edge(false);
  require(dut.sample().result_3.isFullyKnown() &&
          dut.sample().result_3.value().value() == 1,
          "conflicting duplicate was not rejected");
  require(dut.sample().result_1.value().read_data.value() == 0x76543210,
          "conflicting duplicate overwrote receive data");
  std::cout << "PASS identical segment counted once before/after done; conflicting duplicate rejected\n";
}
