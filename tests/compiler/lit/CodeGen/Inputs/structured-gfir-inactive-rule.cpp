// SPDX-License-Identifier: BSD-3-Clause
#include "gfsim/SimSystem.h"
#include "pycircuit_system.hpp"

#include <cstdlib>

using Flag = gfsim::wire<gfsim::Bits<1>>;
using Byte = gfsim::wire<gfsim::Bits<8>>;

static Flag bit(bool value) { return Flag::known(gfsim::Bits<1>{value}); }

static void require(bool condition) {
  if (!condition)
    std::abort();
}

int main() {
  pyc_root root("inactive");
  root.Build();
  root.Reset();
  root.Xfer();

  const auto zero = bit(false), one = bit(true);
  const auto unknown = Flag::unknown();
  const auto highZ = Flag::fromPacked(gfsim::FourState<1>::highImpedance());
  auto stage = [&](bool high, const Flag &enable, const Flag &permit,
                   unsigned data, unsigned saved, unsigned background,
                   bool accepted = true, bool reset = false) {
    root.pyc_7079635f636c6b = bit(high);
    root.pyc_7079635f727374 = bit(reset);
    root.enable = enable;
    root.permit = permit;
    root.data = Byte::known(gfsim::Bits<8>{data});
    root.Work();
    require(root.saved.isFullyKnown() && root.saved.value().value() == saved);
    require(root.background.isFullyKnown() && root.background.value().value() == background);
    require(root.visible.isFullyKnown() && root.visible.value().value() == (data ^ 0x3c));
    gfsim::SimFailureInfo failure;
    require(root.pyc_validate_checks(failure) == accepted);
    if (!accepted) {
      require(failure.phase == gfsim::SimFailurePhase::Check &&
              failure.code == "source_check_failed" && !failure.checkIdJson.empty());
      root.DiscardNext();
    }
  };

  stage(false, unknown, highZ, 0x11, 0, 0);
  root.Xfer();
  stage(true, one, one, 0x11, 0, 0);
  root.Xfer();
  stage(true, highZ, unknown, 0x33, 0x9c, 0x2d);
  root.Xfer();
  stage(false, highZ, unknown, 0x35, 0x9c, 0x2d);
  root.Xfer();

  // A second Work on the same rising level replaces the first proposal.
  // The independent writer still commits the newer shared value.
  stage(true, one, one, 0x22, 0x9c, 0x2d);
  stage(true, zero, highZ, 0x24, 0x9c, 0x2d);
  root.Xfer();
  stage(false, zero, highZ, 0x24, 0x9c, 0x18);
  root.Xfer();

  // The first reached unknown guard fails even when the later guard is false.
  // A corrected retry still sees the same committed low clock.
  stage(true, unknown, zero, 0x20, 0x9c, 0x18, false);
  root.Xfer();
  stage(true, highZ, zero, 0x22, 0x9c, 0x18, false);
  root.Xfer();
  stage(true, one, one, 0x26, 0x9c, 0x18);
  root.Xfer();
  stage(false, unknown, highZ, 0x28, 0x63, 0x1a);
  root.Xfer();
  stage(true, unknown, highZ, 0x28, 0x63, 0x1a, true, true);
  root.Xfer();
  stage(false, zero, highZ, 0x2a, 0, 0);
  root.Xfer();
}
