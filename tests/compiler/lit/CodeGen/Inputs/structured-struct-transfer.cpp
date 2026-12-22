#include "pycircuit_system.hpp"
#include <cassert>
#include <optional>

int main() {
  using gfsim::Bits;
  pyc_dut dut;
  auto &sys = dut.system();
  sys.Build();
  sys.Reset();
  auto step = [&](unsigned n, bool send, std::optional<unsigned> head) {
    pyc_dut::Inputs pins{};
    pins.packet = decltype(pins.packet)::known({Bits<8>{n}, Bits<8>{n ^ 0x5au}});
    pins.other = decltype(pins.other)::known({Bits<8>{n + 1}, Bits<8>{n ^ 0xa5u}});
    pins.send = decltype(pins.send)::known(Bits<1>{send});
    pins.base = decltype(pins.base)::known(Bits<8>{255u - n});
    dut.drive(pins);
    assert(sys.Step() == gfsim::SimStepResult::Running);
    auto out = dut.sample();
    assert(out.direct.isFullyKnown() && out.direct.value().tag.value() == n);
    assert(out.direct.value().data.value() == (n ^ 0x5au));
    assert(out.reversed.isFullyKnown() && out.reversed.value().data.value() == n + 1);
    assert(out.reversed.value().tag.value() == (n ^ 0xa5u));
    assert(out.queued.isFullyKnown());
    auto west = out.queued.value();
    assert(west.valid.toBool() == head.has_value());
    if (head) {
      assert(west.flit.tag.value() == *head);
      assert(west.flit.data.value() == (*head ^ 0x5au));
    }
    assert(out.stable.isFullyKnown() && out.stable.value().value() == 255u - n);
    assert(out.late.isFullyKnown() == send);
    if (send)
      assert(out.late.value().value() == ((256u - n) & 255u));
  };
  step(7, true, std::nullopt);
  step(0, true, 7);
  step(11, false, 0);
  step(42, false, std::nullopt);
}
