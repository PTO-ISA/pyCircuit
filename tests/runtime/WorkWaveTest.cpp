#include "gfsim/WorkWave.h"
#include "gfsim/SimSystem.h"
#include "gtest/gtest.h"

#include <array>
#include <atomic>
#include <stdexcept>

namespace {
using namespace std::chrono_literals;

TEST(WorkWaveTest, EveryItemRunsOnceOnEachWorkerCount) {
  for (unsigned workers : {1u, 2u, 5u}) {
    gfsim::WavePool pool(workers);
    EXPECT_EQ(pool.workers(), workers);
    std::array<std::atomic<unsigned>, 23> counts{};
    std::array<gfsim::WorkItem, counts.size()> tasks{};
    for (std::size_t i = 0; i < tasks.size(); ++i)
      tasks[i] = gfsim::WorkItem{&counts[i], [](void *p) {
                                   ++*static_cast<std::atomic<unsigned> *>(p);
                                 }};
    for (unsigned wave = 0; wave < 3; ++wave)
      pool.run(tasks);
    pool.run({});
    for (const auto &count : counts)
      EXPECT_EQ(count.load(), 3u);
  }
}

TEST(WorkWaveTest, FirstFailureIsRethrownAfterTheWave) {
  struct Slot {
    std::atomic<unsigned> *finished;
    unsigned index;
  };
  gfsim::WavePool pool(4);
  std::atomic<unsigned> finished{0};
  std::array<Slot, 40> slots{};
  std::array<gfsim::WorkItem, slots.size()> tasks{};
  for (unsigned i = 0; i < slots.size(); ++i) {
    slots[i] = {&finished, i};
    tasks[i] = {&slots[i], [](void *p) {
                  const auto &slot = *static_cast<Slot *>(p);
                  if (slot.index % 7 == 3)
                    throw std::runtime_error("task failure");
                  ++*slot.finished;
                }};
  }
  EXPECT_THROW(pool.run(tasks), std::runtime_error);
  // Every other item still ran, and the pool stays usable.
  EXPECT_EQ(finished.load(), 34u);
  EXPECT_NO_THROW(pool.run({}));
}

TEST(WorkWaveTest, GateOpensForSlowWavesAndFallsBackWithoutGain) {
  const double slow = gfsim::WaveGate::thresholdUs() + 50.0;
  gfsim::WaveGate gate;
  gate.record(slow, false, 1);
  EXPECT_FALSE(gate.parallel);
  gate.record(10.0, false, 4);
  EXPECT_FALSE(gate.parallel);
  gate.record(slow, false, 4);
  EXPECT_TRUE(gate.parallel);
  gate.record(slow / 3.0, true, 4);
  EXPECT_TRUE(gate.parallel);
  gate.record(slow, true, 4);
  EXPECT_TRUE(gate.parallel);
  gate.record(slow, true, 4);
  EXPECT_FALSE(gate.parallel);
  // Serial samples pass unnoticed during the cooldown.
  gate.record(slow, false, 4);
  EXPECT_FALSE(gate.parallel);
}

TEST(WorkWaveTest, ParallelTaskStartsWithoutFailures) {
  struct Child {
  } child;
  gfsim::ParallelTask<Child, 3> task{&child};
  EXPECT_EQ(task.child, &child);
  EXPECT_EQ(task.failure.size(), 3u);
  for (const auto &failure : task.failure)
    EXPECT_EQ(failure.phase, gfsim::SimFailurePhase::None);
}
} // namespace
