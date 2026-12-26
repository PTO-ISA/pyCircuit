#include "sources/compact/History.hpp"
#include <array>
#include <cassert>

int main() {
  compact::History model;
  std::array<unsigned, 3> state{18, 18, 18};
  unsigned digest = 18;
  for (unsigned i = 0; i < 40; ++i) {
    const bool enabled = i % 4 != 1;
    model.input_0 = gfsim::Bits<1>(enabled);
    model.input_1 = gfsim::Bits<8>(i);
    for (unsigned retry = 0; retry < 2; ++retry) {
      model.Work();
      assert(model.CanXfer());
      assert(model.output_0.value() == state[0]);
      assert(model.output_1.value() == state[2]);
      assert(model.output_2.value() == digest);
      if (!retry)
        model.Discard();
    }
    if (i == 16) {
      model.Reset();
      state.fill(18);
      digest = 18;
    } else {
      model.Xfer();
      if (enabled) {
        digest = state[0] ^ state[2];
        state = {i, state[0], state[1]};
      }
    }
  }
}
