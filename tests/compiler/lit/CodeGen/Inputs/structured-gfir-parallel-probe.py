"""Exercise the generated dispatch with a deterministic cost decision."""

import argparse
import re
from pathlib import Path

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("generated", type=Path)
parser.add_argument(
    "mode",
    nargs="?",
    choices=("reverse", "observe", "threshold-only"),
    default="reverse",
)
args = parser.parse_args()
root = args.generated
dispatch = re.compile(r"(\w+)->run\((\w+)\);")
changed = sampled_work = 0
for source in root.rglob("*.cpp"):
    text = source.read_text()
    if not dispatch.search(text):
        continue
    cost = (
        r"batch_probe::dispatch(\1, \2)"
        if args.mode == "observe"
        else r"(\1->workers() > 1)"
    )
    text, thresholds = re.subn(r"(\w+)->shouldDispatch\(([^()]*)\)", cost, text)
    if not thresholds:
        raise SystemExit("generated dispatch has no cost selection to override")
    if args.mode == "observe":
        text, samples = re.subn(
            r"^(void (?:\w+::)+Work\(\) \{)$",
            r"\1\n  ++batch_probe::workSample;",
            text,
            flags=re.MULTILINE,
        )
        sampled_work += samples
    if args.mode != "threshold-only":
        text = dispatch.sub(r"batch_probe::run(\1, \2);", text)
        text = '#include "batch_probe.hpp"\n' + text
    source.write_text(text)
    changed += 1
if args.mode == "threshold-only":
    raise SystemExit()
if not changed:
    raise SystemExit("no generated sibling dispatch")
if args.mode == "observe" and sampled_work != 1:
    raise SystemExit("expected one generated System work entry")

(root / "batch_probe.hpp").write_text(
    r"""
#pragma once
#include "gfsim/WorkExecutor.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <mutex>
#include <stdexcept>
#include <thread>

namespace batch_probe {
inline std::atomic<unsigned> workerCalls{0};
inline std::atomic<unsigned> reversedFailures{0};
inline constexpr bool reverseOrder = @REVERSE@;
inline unsigned workSample = 0;

inline bool dispatch(gfsim::WorkExecutor *executor, std::span<const std::size_t> work,
                     std::size_t) {
  return executor->workers() > 1 &&
         std::count_if(work.begin(), work.end(), [](auto count) { return count > 0; }) >= 2;
}

inline void run(gfsim::WorkExecutor *executor, std::span<const gfsim::WorkItem> items) {
  if (items.size() != 2)
    throw std::logic_error("the feedback fixture needs both sibling callbacks");
  struct Batch {
    const std::thread::id coordinator = std::this_thread::get_id();
    std::mutex mutex;
    std::condition_variable complete;
    bool laterDone = false;
    bool laterFailed = false;
  } batch;
  struct Call {
    Batch &batch;
    const gfsim::WorkItem &item;
    bool earlier;

    static void invoke(void *context) {
      auto &call = *static_cast<Call *>(context);
      if (std::this_thread::get_id() != call.batch.coordinator)
        ++workerCalls;
      if constexpr (!reverseOrder) {
        call.item.work(call.item.instance);
        return;
      }
      bool laterFailed = false;
      if (call.earlier) {
        // Start the earlier callback after the later callback has finished.
        std::unique_lock lock(call.batch.mutex);
        if (!call.batch.complete.wait_for(lock, std::chrono::seconds(5),
                                          [&] { return call.batch.laterDone; }))
          throw std::logic_error("sibling callbacks did not run concurrently");
        laterFailed = call.batch.laterFailed;
      }
      try {
        call.item.work(call.item.instance);
      } catch (...) {
        if (!call.earlier)
          call.finish(true);
        else if (laterFailed)
          ++reversedFailures;
        throw;
      }
      if (!call.earlier)
        call.finish(false);
    }

    void finish(bool failed) {
      std::lock_guard lock(batch.mutex);
      batch.laterFailed = failed;
      batch.laterDone = true;
      batch.complete.notify_one();
    }
  };
  Call first{batch, items[0], true}, second{batch, items[1], false};
  const std::array calls{gfsim::WorkItem{&first, Call::invoke},
                         gfsim::WorkItem{&second, Call::invoke}};
  const auto before = workerCalls.load();
  executor->run(calls);
  if (!reverseOrder && workerCalls.load() > before)
    std::fprintf(stderr, "worker batch sample=%u\n", workSample);
}
} // namespace batch_probe
""".replace(
        "@REVERSE@", "true" if args.mode == "reverse" else "false"
    )
)
