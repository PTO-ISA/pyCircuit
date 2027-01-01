#include "gfsim/WorkWave.h"
#include "gtest/gtest.h"

namespace {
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
} // namespace
