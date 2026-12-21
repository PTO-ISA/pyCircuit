#include "pycircuit_system.hpp"

#include <array>
#include <cstdlib>
#include <deque>
#include <iostream>

void require(bool condition, const char *message) {
  if (!condition) {
    std::cerr << message << '\n';
    std::abort();
  }
}

// The oracle stores literal planes and queue contents, with no DUT helpers.
struct Planes {
  unsigned value, known, z;
  Planes data() const { return {value >> 8, known >> 8, z >> 8}; }
};

template <unsigned W> auto known(unsigned value) {
  return gfsim::wire<gfsim::Bits<W>>::known(gfsim::Bits<W>{value});
}

template <class Wire> void expect(const Wire &actual, Planes expected) {
  const auto &bits = actual.packed();
  require(bits.value().word(0) == expected.value &&
              bits.knownMask().word(0) == expected.known &&
              bits.zMask().word(0) == expected.z,
          "value/known/Z planes differ");
}

class System final : public gfsim::SimSystem {
public:
  explicit System(pyc_root &root) : root_(root) {
    require(AddModule(root), "register root");
  }

private:
  bool Precheck() noexcept override {
    gfsim::SimFailureInfo failure;
    return root_.pyc_validate_checks(failure);
  }
  pyc_root &root_;
};

struct Oracle {
  std::array<Planes, 2> rows{{{7, 255, 0}, {7, 255, 0}}};
  std::array<std::deque<Planes>, 2> queues;
  bool previousHigh = false;

  void verify(const pyc_root &root, Planes packet, unsigned index,
              unsigned query) const {
    const auto projected = packet.data();
    const auto selected = rows[index];
    const unsigned difference = (selected.value ^ query) & selected.known;
    // Logical equality: a known mismatch is false; unresolved equality is X.
    const bool equal = difference == 0 && selected.known == 255;
    const bool decided = difference != 0 || equal;
    expect(root.status,
           {(projected.value << 17) | (selected.value << 9) | (difference << 1) | equal,
            (projected.known << 17) | (selected.known << 9) | (selected.known << 1) | decided,
            (projected.z << 17) | (selected.z << 9)});
    const auto queue = [&](unsigned i, const auto &ready, const auto &valid,
                           const auto &head) {
      expect(ready, {unsigned(queues[i].size() < 2), 1, 0});
      expect(valid, {unsigned(!queues[i].empty()), 1, 0});
      if (!queues[i].empty())
        expect(head, queues[i].front());
    };
    queue(0, root.ready_left, root.valid_left, root.head_left);
    queue(1, root.ready_right, root.valid_right, root.head_right);
  }

  void commit(bool high, bool reset, Planes packet, unsigned index,
              bool offer, bool takeLeft, bool takeRight) {
    if (high && !previousHigh) {
      if (reset) {
        *this = Oracle{};
      } else {
        rows[index] = packet.data();
        for (unsigned i = 0; i < 2; ++i) {
          const bool push = offer && queues[i].size() < 2;
          if (!queues[i].empty() && (i == 0 ? takeLeft : takeRight))
            queues[i].pop_front();
          if (push)
            queues[i].push_back(packet);
        }
      }
    }
    previousHigh = high;
  }
};

int main() {
  pyc_root root("shared");
  System system(root);
  system.Build();
  system.Reset();
  Oracle oracle;
  const Planes a{0x1709, 0xffff, 0};
  // Both fields contain X/Z, with canonical zeros in their unknown value bits.
  const Planes b{0x2401, 0x3cc3, 0x4010};
  const Planes c{0x9503, 0xffff, 0};
  const Planes d{0x0000, 0x00ff, 0xff00};

  auto sample = [&](bool high, Planes packet, unsigned index, unsigned query,
                    bool offer, bool takeLeft, bool takeRight,
                    bool reset = false, bool fail = false) {
    root.pyc_7079635f636c6b = known<1>(high);
    root.pyc_7079635f727374 = known<1>(reset);
    root.packet = decltype(root.packet)::fromPacked(gfsim::FourState<16>::fromMasks(
        gfsim::Bits<16>{packet.value}, gfsim::Bits<16>{packet.known},
        gfsim::Bits<16>{packet.z}));
    root.index = known<1>(index);
    root.query = known<8>(query);
    root.offer = known<1>(offer);
    root.take_left = known<1>(takeLeft);
    root.take_right = known<1>(takeRight);
    root.check = fail ? decltype(root.check)::unknown() : known<1>(1);
    const auto cycle = system.cycle();
    const auto status = system.Step();
    if (fail) {
      require(status == gfsim::SimStepResult::Failed && system.cycle() == cycle,
              "late check failure advanced system");
      // Even an explicit Xfer after failure must not publish FIFO/table candidates.
      root.Xfer();
      root.check = known<1>(1);
      root.Work();
      oracle.verify(root, packet, index, query);
      root.DiscardNext();
    } else {
      require(status == gfsim::SimStepResult::Running, "sample failed");
      oracle.verify(root, packet, index, query);
      oracle.commit(high, reset, packet, index, offer, takeLeft, takeRight);
    }
  };
  auto tick = [&](Planes packet, unsigned index, unsigned query, bool offer,
                  bool takeLeft, bool takeRight, bool reset = false) {
    sample(false, packet, index, query, offer, takeLeft, takeRight, reset);
    sample(true, packet, index, query, offer, takeLeft, takeRight, reset);
  };

  tick(a, 0, 7, true, false, false);
  // Changing inputs on repeated low samples must refresh both shared outputs.
  sample(false, c, 1, 7, true, false, false);
  sample(false, b, 0, 0x17, true, true, false);
  sample(true, b, 0, 0x17, true, true, false);
  // Left replaces its head; right is full and must retain its own earlier copy.
  tick(c, 0, 0x24, true, true, false);
  tick(d, 1, 7, true, false, true);
  tick(a, 1, 0, false, true, true);
  tick(b, 0, 0x95, true, false, false, true);
  tick(c, 0, 7, true, false, false);
  sample(false, d, 1, 7, true, true, false);
  sample(true, d, 1, 7, true, true, false, false, true);
  system.Reset();
  oracle = Oracle{};
  tick(b, 0, 7, true, false, false);
  tick(a, 0, 0x24, false, true, true);
}
