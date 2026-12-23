#include "gfsim/SimSystem.h"
#include "gfsim/fifo.h"
#include "gtest/gtest.h"

namespace {

using Control = gfsim::wire<gfsim::Bits<1>>;
using Payload = gfsim::wire<gfsim::Bits<13>>;

Control control(bool value) { return Control::known(gfsim::Bits<1>{value}); }

class DelayedFifo final : public gfsim::SimModule {
  using Kernel =
      gfsim::fifo_kernel<gfsim::Bits<13>, 4,
                         gfsim::QueueReadyPolicy::LocalOccupancy, 3>;

public:
  using SimModule::SimModule;

  Control reset = control(false), offer = control(false), take = control(false);
  Payload input;

  bool readable() const { return Kernel::readValid(current_).value().toBool(); }
  auto head() const { return Kernel::readData(current_).value().word(0); }
  auto windowLimit() const { return Kernel::windowLimit(current_, pending_, 8); }

private:
  bool HasWork() const noexcept override { return true; }
  void Work() override { Kernel::work(current_, inputs(), pending_, outputs()); }
  void Xfer() noexcept override { Kernel::xfer(current_, pending_, outputs()); }
  void Reset() noexcept override { Kernel::reset(current_, inputs(), pending_); }
  void DiscardNext() noexcept override { Kernel::discard(current_, pending_); }

  Kernel::Inputs inputs() const { return {clock_, reset, offer, input, take}; }
  Kernel::Outputs outputs() { return {ready_, valid_, data_}; }

  const Control clock_ = control(true);
  Kernel::Current current_;
  Kernel::Pending pending_;
  Control ready_, valid_;
  Payload data_;
};

class CheckedSystem final : public gfsim::SimSystem {
public:
  explicit CheckedSystem(const DelayedFifo &idle) : idle_(idle) {}

  bool reject = false;
  bool idleHasProposal = false;

private:
  bool Precheck() noexcept override {
    idleHasProposal = idle_.windowLimit() == 0;
    return !reject;
  }

  const DelayedFifo &idle_;
};

TEST(FifoSingleEdgeRuntimeTest, IdleEdgesPreserveRefillResetAndDiscard) {
  using gfsim::SimStepResult;
  DelayedFifo idle("idle"), companion("companion");
  CheckedSystem system(idle);
  ASSERT_TRUE(system.AddModule(idle));
  ASSERT_TRUE(system.AddModule(companion));
  system.Build();
  system.Reset();

  for (unsigned i = 0; i != 9; ++i)
    ASSERT_EQ(system.Step(), SimStepResult::Running);
  EXPECT_FALSE(idle.readable());

  idle.input = Payload::known(gfsim::Bits<13>{0x155});
  idle.offer = control(true);
  ASSERT_EQ(system.Step(), SimStepResult::Running);
  EXPECT_FALSE(idle.readable());
  idle.offer = control(false);
  ASSERT_EQ(system.Step(), SimStepResult::Running);
  EXPECT_FALSE(idle.readable());
  ASSERT_EQ(system.Step(), SimStepResult::Running);
  EXPECT_TRUE(idle.readable());
  EXPECT_EQ(idle.head(), 0x155u);

  idle.take = control(true);
  ASSERT_EQ(system.Step(), SimStepResult::Running);
  idle.take = control(false);
  EXPECT_FALSE(idle.readable());

  companion.input = Payload::known(gfsim::Bits<13>{0x77});
  companion.offer = control(true);
  ASSERT_EQ(system.Step(), SimStepResult::Running);
  companion.offer = control(false);
  ASSERT_EQ(system.Step(), SimStepResult::Running);
  EXPECT_FALSE(companion.readable());

  // This sample would mature the companion's token if the late check passed.
  const auto cycle = system.cycle();
  system.reject = true;
  EXPECT_EQ(system.Step(), SimStepResult::Failed);
  EXPECT_EQ(system.failureInfo().phase, gfsim::SimFailurePhase::Check);
  EXPECT_EQ(system.cycle(), cycle);
  EXPECT_TRUE(system.idleHasProposal);
  EXPECT_EQ(idle.windowLimit(), 3u);
  EXPECT_FALSE(companion.readable());

  system.Reset();
  EXPECT_EQ(system.cycle(), 0u);
  EXPECT_FALSE(idle.readable());
  EXPECT_FALSE(companion.readable());
  system.reject = false;
  idle.offer = control(true);
  ASSERT_EQ(system.Step(), SimStepResult::Running);
  idle.offer = control(false);
  idle.reset = control(true);
  ASSERT_EQ(system.Step(), SimStepResult::Running);
  idle.reset = control(false);
  for (unsigned i = 0; i != 3; ++i)
    ASSERT_EQ(system.Step(), SimStepResult::Running);
  EXPECT_FALSE(idle.readable());
  EXPECT_FALSE(companion.readable());
}

} // namespace
