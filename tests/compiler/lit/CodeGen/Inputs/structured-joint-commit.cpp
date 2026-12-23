#include "sources/joint/Pipe.hpp"
#include <gfsim/SimSystem.h>
#include <cassert>

struct Root final : gfsim::SimModule {
  Root() : SimModule("pipe") {}
  joint::Pipe pipe;
  bool resetting = false;
  bool HasWork() const noexcept override { return true; }
  void Work() override { pipe.Work(); }
  bool CanXfer() const noexcept override { return pipe.CanXfer(); }
  void DiscardNext() noexcept override { pipe.Discard(); }
  void Reset() noexcept override { resetting = true; }
  void Xfer() noexcept override {
    if (resetting) {
      pipe.Reset();
      resetting = false;
    } else {
      pipe.Xfer();
    }
  }
};

struct System final : gfsim::SimSystem {
  Root root;
  bool Precheck() noexcept override {
    const auto &p = root.pipe;
    assert(p.CanXfer() && p.fire_independent);
    const bool moves = cycle() == 1 || cycle() == 5;
    assert(p.fire_transfer == moves && p.available_0 == moves);
    assert(p.req_ingress.pop == moves && p.req_egress.push() == moves);
    if (moves)
      assert(p.output_0.value() == (cycle() == 1 ? 7 : 18));
    return cycle() != 5; // A system veto after the second transfer is ready.
  }
};

int main() {
  using gfsim::Bits;
  using gfsim::SimStepResult;
  System sys;
  assert(sys.AddModule(sys.root));
  sys.Build();
  sys.Reset();
  auto &p = sys.root.pipe;
  auto check = [&](unsigned ticks, unsigned count, unsigned sum,
                   unsigned ingress, unsigned egress) {
    assert(p.state_ticks.value() == ticks && p.state_count.value() == count);
    assert(p.child_adder.state_total.value() == sum);
    const auto &rows = p.state_entries.current();
    assert(rows[0].value() == 0 && rows[1].value() == sum);
    auto head = [](const auto &queue, unsigned data) {
      assert(queue.size() == (data != 0) && queue.valid() == (data != 0));
      if (data)
        assert(queue.front().value() == data);
    };
    head(p.queue_ingress, ingress);
    head(p.queue_egress, egress);
  };
  auto step = [&](unsigned value, bool take = false) {
    p.input_0 = Bits<1>{value != 0};
    p.input_1 = Bits<8>{value};
    p.input_2 = Bits<1>{take};
    assert(sys.Step() == SimStepResult::Running);
  };
  step(7);
  check(1, 0, 0, 7, 0);
  step(0);
  check(2, 1, 7, 0, 7);
  step(11);
  check(3, 1, 7, 11, 7);
  step(0); // Full egress rejects transfer but the independent Rule commits.
  check(4, 1, 7, 11, 7);
  step(0, true); // Local occupancy still forbids replacement on a full edge.
  check(5, 1, 7, 11, 0);

  p.input_2 = Bits<1>{0};
  assert(sys.Step() == SimStepResult::Failed);
  assert(sys.failureInfo().phase == gfsim::SimFailurePhase::Check);
  assert(sys.cycle() == 5 && !p.CanXfer());
  assert(!p.req_ingress.pop && !p.req_egress.push());
  check(5, 1, 7, 11, 0);

  // SimSystem failure is terminal until reset. Probe the generated model
  // directly to test manual discard and retry from its preserved state.
  for (unsigned attempt = 0; attempt < 2; ++attempt) {
    p.Work();
    assert(p.CanXfer() && p.fire_transfer && p.fire_independent);
    assert(p.available_0 && p.output_0.value() == 18);
    check(5, 1, 7, 11, 0);
    if (attempt == 0) {
      p.Discard();
      assert(!p.CanXfer() && !p.req_ingress.pop && !p.req_egress.push());
      check(5, 1, 7, 11, 0);
    }
  }
  p.Xfer();
  check(6, 2, 18, 0, 18);
  sys.Reset();
  check(0, 0, 0, 0, 0);
}
