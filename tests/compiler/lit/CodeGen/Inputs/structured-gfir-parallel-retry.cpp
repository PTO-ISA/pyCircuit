#include "pycircuit_system.hpp"

#include <cstdlib>
#include <iostream>
#include <string>

namespace {
auto level(bool value) {
  return gfsim::wire<gfsim::Bits<1>>::known(gfsim::Bits<1>{value});
}

void require(bool success, const char *message) {
  if (!success) {
    std::cerr << message << '\n';
    std::exit(1);
  }
}
} // namespace

int main(int argc, char **argv) {
  require(argc == 2, "expected worker count");
  gfsim::WorkExecutor executor(std::stoul(argv[1]));
  pyc_root root("retry", &executor);
  root.pyc_7079635f636c6b = level(false);
  root.pyc_7079635f727374 = level(false);
  root.allow = level(false);
  root.bad = level(false);
  root.data = decltype(root.data)::known(gfsim::Bits<128>{13});
  root.mask = decltype(root.mask)::known(gfsim::Bits<128>{19});
  root.Reset();
  root.Xfer();
  root.Work();
  root.Xfer();

  root.pyc_7079635f636c6b = level(true);
  root.allow = level(true);
  root.bad = decltype(root.bad)::unknown();
  bool failed = false;
  try {
    root.Work();
  } catch (const gfsim::FourStateViolation &) {
    failed = true;
  }
  require(failed, "unknown FIFO offer must fail evaluation");

  root.bad = level(false);
  root.Work();
  root.Xfer();
  root.pyc_7079635f636c6b = level(false);
  root.Work();
  require(root.accepted.isFullyKnown() && !root.accepted.value().toBool(),
          "same-edge retry observed availability from the failed Work");
  root.Xfer();

  root.pyc_7079635f636c6b = level(true);
  root.Work();
  root.Xfer();
  root.pyc_7079635f636c6b = level(false);
  root.Work();
  require(root.accepted.isFullyKnown() && root.accepted.value().toBool(),
          "following edge did not observe the successful relay preparation");
}
