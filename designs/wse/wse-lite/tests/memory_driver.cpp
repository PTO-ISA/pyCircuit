#include "component.hpp"

int main() {
  Component sim;
  auto &pins = sim.pins;
  pins.enabled = known<1>(1);
  pins.read_req = decltype(pins.read_req)::known({});
  pins.write_req = decltype(pins.write_req)::known({});
  sim.reset();
  types::Access read{}, write{};
  for (unsigned i = 0; i < 10; ++i) {
    types::Access next_read{Bits<1>{i < 8}, Bits<32>{0x6400000u + i * 52},
                            Bits<6>{52}};
    types::Access next_write{Bits<1>{i > 1 && i < 9},
                             Bits<32>{0xfff00000u + i * 36}, Bits<6>{36}};
    pins.read_req = decltype(pins.read_req)::known(next_read);
    pins.write_req = decltype(pins.write_req)::known(next_write);
    auto out = sim.cycle();
    auto verify = [](auto &response, types::Access expected) {
      auto value = response.value();
      require(response.isFullyKnown() && value.valid == expected.valid &&
                  (!expected.valid.value() || (value.addr == expected.addr &&
                                               value.size == expected.size)),
              "one-cycle completion mismatch");
    };
    require(out.result_2.value().value() && out.result_3.value().value(),
            "memory not ready");
    verify(out.result_0, read);
    verify(out.result_1, write);
    read = next_read;
    write = next_write;
  }
  std::cout
      << "PASS simultaneous one-cycle reads and writes, including bubbles\n";
}
