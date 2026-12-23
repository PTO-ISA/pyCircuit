// SPDX-License-Identifier: BSD-3-Clause
#include "pycircuit_system.hpp"

using gfsim::Bits;
using gfsim::QueueReadyPolicy;
using pyc_behavior::Fifo;
using pyc_behavior::level;

int main() {
  pyc_root root("queue-window");
  root.Build();
  root.Reset();
  if (root.pyc_fifo_window_limit(8) != 0)
    return 1;
  root.Xfer();
  if (root.pyc_fifo_window_limit(8) != 3)
    return 1;
  Fifo<Bits<8>, 6, QueueReadyPolicy::LocalOccupancy, 3> queue;
  if (queue.windowLimit(8) != 0)
    return 1;
  queue.reset();
  queue.commit();
  if (queue.windowLimit(8) != 3 || queue.windowLimit(2) != 2 ||
      queue.windowLimit(0) != 0)
    return 1;

  const auto data = gfsim::wire<Bits<8>>::known(Bits<8>{42});
  auto offer = [&](bool high) {
    queue.prepare(level(high), level(false), level(true), data, level(false));
  };
  for (unsigned i = 0; i < 4; ++i) {
    offer(false);
    queue.commit();
    offer(true);
    queue.commit();
  }
  // Four committed tokens leave two slots. A pending fifth push blocks the
  // preview until it is discarded.
  offer(false);
  queue.commit();
  offer(true);
  if (queue.windowLimit(8) != 0)
    return 1;
  queue.discard();
  if (queue.windowLimit(8) != 2)
    return 1;
  offer(true);
  queue.commit();
  if (queue.windowLimit(8) != 1)
    return 1;
  offer(false);
  queue.commit();
  offer(true);
  queue.commit();
  if (queue.windowLimit(8) != 1 || pyc_behavior::isOne(queue.ready(level(true))))
    return 1;

  Fifo<Bits<8>, 6, QueueReadyPolicy::LocalOccupancy, 3> delayed;
  delayed.reset();
  delayed.commit();
  // At the next edge the first push matures. The second contains X, which
  // must be retained in the consumer snapshot while it advances independently.
  const auto mixed = decltype(data)::fromPacked(gfsim::FourState<8>::fromMasks(
      Bits<8>{0x7d}, Bits<8>{0x0f}, Bits<8>{0x30}));
  for (const auto &payload : {data, mixed}) {
    for (bool high : {false, true}) {
      delayed.prepare(level(high), level(false), level(true), payload, level(false));
      delayed.commit();
    }
  }
  unsigned visited = 0;
  bool matched = true;
  auto consume = [&](std::uint64_t step, const auto &valid, const auto &value) {
    ++visited;
    matched &= pyc_behavior::isOne(valid) == (step != 0);
    if (step == 1)
      matched &= value.isFullyKnown() && value.value().word(0) == 42;
    if (step == 2)
      matched &= value.packed().value() == mixed.packed().value() &&
                 value.packed().knownMask() == mixed.packed().knownMask() &&
                 value.packed().zMask() == mixed.packed().zMask();
    return level(true);
  };
  if (delayed.visitConsumerWindow(4, consume) ||
      !delayed.visitConsumerWindow(3, consume) || !matched || visited != 3 ||
      pyc_behavior::isOne(delayed.valid()))
    return 1;
  // An undetermined effective pop at the first mature row aborts the visit.
  // Its private prefix must not change the committed queue or a second visit.
  try {
    delayed.visitConsumerWindow(3, [](std::uint64_t, const auto &, const auto &) {
      return pyc_behavior::Level::unknown();
    });
    return 1;
  } catch (const gfsim::FourStateViolation &) {
  }
  if (!delayed.visitConsumerWindow(3, consume) || !matched || visited != 6)
    return 1;
  delayed.prepare(level(false), level(false), level(false), data, level(false));
  if (delayed.visitConsumerWindow(1, consume) || visited != 6)
    return 1;
  delayed.discard();

  Fifo<Bits<8>, 6, QueueReadyPolicy::DownstreamPop, 3> backpressured;
  backpressured.reset();
  backpressured.commit();
  return backpressured.windowLimit(8) == 0 ? 0 : 1;
}
