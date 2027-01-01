#ifndef GFSIM_WORKWAVE_H
#define GFSIM_WORKWAVE_H

#include "gfsim/SimSystem.h"
#include "gfsim/WorkExecutor.h"

#include <array>
#include <cstddef>
#include <cstdlib>

namespace gfsim {

// One child's calls in a parallel wave. Each call records its own failure;
// the caller merges them in call order once the wave returns.
template <class Child, std::size_t Calls> struct ParallelTask {
  Child *child = nullptr;
  std::array<SimFailureInfo, Calls> failure{};
};

// Chooses serial or parallel execution for one wave of child calls.
struct WaveGate {
  bool parallel = false;
  double serialUs = 0.0;
  unsigned strikes = 0;
  unsigned cooldown = 0;
  static constexpr double minGainUs = 30.0;
  // A wave turns parallel only once its serial time exceeds this threshold.
  static double thresholdUs() noexcept {
    static const double value = [] {
      const char *text = std::getenv("PYC_PAR_MIN_US");
      const double parsed = text ? std::strtod(text, nullptr) : 0.0;
      return parsed > 0.0 ? parsed : 100.0;
    }();
    return value;
  }
  void record(double elapsedUs, bool ranParallel, unsigned workers) noexcept {
    if (workers <= 1) {
      serialUs = elapsedUs;
      parallel = false;
      strikes = 0;
      cooldown = 0;
      return;
    }
    if (!ranParallel) {
      if (cooldown > 0) {
        --cooldown;
        return;
      }
      serialUs = elapsedUs;
      if (elapsedUs >= thresholdUs()) {
        parallel = true;
        strikes = 0;
      }
      return;
    }
    if (elapsedUs + minGainUs > serialUs) {
      if (++strikes >= 2) {
        parallel = false;
        strikes = 0;
        cooldown = 16;
      }
    } else {
      strikes = 0;
    }
  }
};

} // namespace gfsim

#endif // GFSIM_WORKWAVE_H
