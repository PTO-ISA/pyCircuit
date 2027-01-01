#ifndef GFSIM_WORKEXECUTOR_H
#define GFSIM_WORKEXECUTOR_H

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <initializer_list>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <span>
#include <stdexcept>
#include <thread>
#include <utility>
#include <vector>

namespace gfsim {

struct WorkItem {
  void *instance;
  void (*work)(void *);
};

// Tasks and their instances are borrowed and must remain valid until run
// returns. No hardware ownership is transferred.
class WorkExecutor {
public:
  explicit WorkExecutor(std::size_t workers = 1) : workers_(workers) {
    if (workers == 0)
      throw std::invalid_argument("WorkExecutor workers must be positive");
  }

  ~WorkExecutor() {
    std::lock_guard runLock(runMutex_);
    stopAndJoin();
  }

  WorkExecutor(const WorkExecutor &) = delete;
  WorkExecutor &operator=(const WorkExecutor &) = delete;
  WorkExecutor(WorkExecutor &&) = delete;
  WorkExecutor &operator=(WorkExecutor &&) = delete;

  std::size_t workers() const noexcept { return workers_; }
  bool isWorkerThread() const noexcept {
    const Frame *local = localFrame();
    const Frame *home = frameSlot_();
    return participates(local) || (home != local && participates(home));
  }

  void run(std::span<const WorkItem> items) {
    validate(items);
    if (items.empty())
      return;
    if (isWorkerThread()) {
      runSerial(items);
      return;
    }

    std::lock_guard lock(runMutex_);
    const Frame frame = captureFrame();
    if (items.size() > 1)
      startWorkers();
    const auto active = std::min({workers_, items.size(), threads_.size() + 1});
    if (active == 1) {
      withFrame(frame, [&] { runSerial(items); });
      return;
    }

    const auto published = Clock::now();
    const auto interval = published - previousDispatch_;
    previousDispatch_ = published;
    // Back-to-back calibration misses the quiet part of a sampled run.
    // Keep recently active workers warm across a short measured interval,
    // then let them park normally during a longer pause.
    constexpr auto warmLimit = std::chrono::microseconds(200);
    const auto warm = interval < warmLimit
                          ? std::min(2 * interval, Clock::duration(warmLimit))
                          : Clock::duration::zero();
    Batch batch{frame, items, active, warm};
    batch_ = &batch;
    publish(active - 1);
    runLane(batch, 0);
    for (std::size_t lane = 0; lane < active - 1; ++lane) {
      const auto issued =
          groups_[lane / groupWidth].value.load(std::memory_order_relaxed);
      const unsigned previous = (issued & (1u << (lane % groupWidth))) ? 0 : 1;
      waitForToggle(completed_[lane], 1, previous);
    }
    batch_ = nullptr;
    if (batch.failure)
      std::rethrow_exception(batch.failure);
  }

  static void runInline(std::span<const WorkItem> items) {
    validate(items);
    runSerial(items);
  }

  // Only called at generated model construction. A unit is a pass over
  // a 64-bit word. Use zero for an operation without a work estimate.
  static constexpr std::size_t wordWork(std::size_t lanes, std::size_t width) {
    const std::size_t words = width / 64 + (width % 64 != 0);
    const auto limit = std::numeric_limits<std::size_t>::max();
    return words && lanes > limit / words ? limit : lanes * words;
  }

  static constexpr std::size_t
  totalWork(std::initializer_list<std::size_t> estimates) {
    const auto limit = std::numeric_limits<std::size_t>::max();
    std::size_t result = 0;
    for (std::size_t estimate : estimates)
      result += std::min(estimate, limit - result);
    return result;
  }

  // Charge additional caller-side preparation and input copies before
  // comparing the expected savings against the measured dispatch cost.
  bool shouldDispatch(std::span<const std::size_t> estimates,
                      std::size_t coordinatorWords = 0) {
    const std::size_t width = estimates.size();
    if (width < 2 || workers_ == 1 || isWorkerThread())
      return false;
    const auto active = std::min(workers_, width);
    std::vector<long double> loads(active);
    long double total = 0;
    for (std::size_t i = 0; i < width; ++i) {
      loads[i % active] += estimates[i];
      total += estimates[i];
    }
    const long double saved =
        total - *std::max_element(loads.begin(), loads.end());
    if (saved <= coordinatorWords)
      return false;
    std::lock_guard lock(calibrationMutex_);
    if (nsPerWord_ == 0)
      nsPerWord_ = measureWordWork();
    auto slot = dispatchNs_.find(width);
    if (slot == dispatchNs_.end()) {
      const double cost = measureDispatch(width);
      slot = dispatchNs_.emplace(width, cost).first;
    }
    return (saved - coordinatorWords) * nsPerWord_ > slot->second;
  }

private:
  using Clock = std::chrono::steady_clock;
  static double nanoseconds(Clock::duration elapsed) {
    return std::chrono::duration<double, std::nano>(elapsed).count();
  }

  static double measureWordWork() {
    // A dependent native word loop is a small representative datapath.
    // The observable sink prevents the compiler from deleting the trial.
    constexpr unsigned iterations = 4096;
    double fastest = std::numeric_limits<double>::infinity();
    for (unsigned trial = 0; trial < 4; ++trial) {
      const auto start = Clock::now();
      std::uint64_t word = start.time_since_epoch().count();
      for (unsigned i = 0; i < iterations; ++i)
        word = std::rotl(word ^ 0x778ce194b5af230dULL, 7) + i;
      [[maybe_unused]] volatile std::uint64_t sink = word;
      fastest =
          std::min(fastest, nanoseconds(Clock::now() - start) / iterations);
    }
    return fastest;
  }

  double measureDispatch(std::size_t width) {
    const std::vector<WorkItem> tasks(width, {nullptr, +[](void *) {}});
    for (unsigned warmup = 0; warmup < 3; ++warmup)
      run(tasks);
    std::array<double, 7> samples;
    for (auto &sample : samples) {
      const auto start = Clock::now();
      run(tasks);
      sample = nanoseconds(Clock::now() - start);
    }
    std::sort(samples.begin(), samples.end());
    // Give the estimate one observed interquartile range of headroom.
    return samples[3] + (samples[5] - samples[1]);
  }

  static void validate(std::span<const WorkItem> items) {
    for (const WorkItem &item : items)
      if (!item.work)
        throw std::invalid_argument("WorkExecutor task needs a Work callback");
  }

  static void runSerial(std::span<const WorkItem> items) {
    std::exception_ptr first;
    for (const WorkItem &item : items) {
      try {
        item.work(item.instance);
      } catch (...) {
        if (!first)
          first = std::current_exception();
      }
    }
    if (first)
      std::rethrow_exception(first);
  }

  struct Frame {
    const WorkExecutor *pool;
    const Frame *parent;
    const Frame *otherParent;
  };

  // Use the creating image's TLS for borrowed SDK pools. A callback may call
  // run() from a shared library whose inline thread_local is a different one.
  static const Frame *&localFrame() noexcept {
    static thread_local const Frame *frame = nullptr;
    return frame;
  }
  using FrameSlot = const Frame *&(*)() noexcept;
  const FrameSlot frameSlot_ = &localFrame;

  template <class Match>
  static bool anyFrame(const Frame *frame, Match match) noexcept {
    for (; frame; frame = frame->parent)
      if (match(frame) ||
          (frame->otherParent && anyFrame(frame->otherParent, match)))
        return true;
    return false;
  }

  Frame captureFrame() const noexcept {
    const Frame *local = localFrame();
    const Frame *home = frameSlot_();
    if (!local)
      return {this, home, nullptr};
    if (!home || local == home || anyFrame(local, [&](const Frame *ancestor) {
          return ancestor == home;
        }))
      return {this, local, nullptr};
    if (anyFrame(home,
                 [&](const Frame *ancestor) { return ancestor == local; }))
      return {this, home, nullptr};
    // A callback reached through a different image can see two independent
    // views of its caller ancestry. Carry both to a new background lane.
    return {this, local, home};
  }

  bool participates(const Frame *frame) const noexcept {
    return anyFrame(frame, [this](const Frame *ancestor) {
      return ancestor->pool == this;
    });
  }

  class FrameBinding {
  public:
    FrameBinding(const Frame *&slot, const Frame &frame) noexcept
        : slot_(slot), old_(std::exchange(slot_, &frame)) {}
    ~FrameBinding() { slot_ = old_; }

  private:
    const Frame *&slot_;
    const Frame *old_;
  };

  struct PendingBindings {
    const Frame *parent;
    const PendingBindings *next;
  };

  template <class Action>
  static void bindAncestors(const Frame *parent, const Frame &frame,
                            const PendingBindings *pending, Action &action) {
    if (!parent) {
      if (pending)
        bindAncestors(pending->parent, frame, pending->next, action);
      else
        action();
      return;
    }
    // A new worker can reenter any ancestor pool through its creating image,
    // including when the worker's own image has a different TLS slot.
    FrameBinding binding(parent->pool->frameSlot_(), frame);
    const PendingBindings other{parent->otherParent, pending};
    bindAncestors(parent->parent, frame, other.parent ? &other : pending,
                  action);
  }

  template <class Action>
  static void withFrame(const Frame &frame, Action action) {
    FrameBinding home(frame.pool->frameSlot_(), frame);
    FrameBinding local(localFrame(), frame);
    if (frame.parent) {
      const PendingBindings other{frame.otherParent, nullptr};
      bindAncestors(frame.parent, frame, other.parent ? &other : nullptr,
                    action);
      return;
    }
    action();
  }

  struct Batch {
    const Frame &frame;
    std::span<const WorkItem> items;
    std::size_t stride;
    Clock::duration warm;
    std::mutex errorMutex{};
    std::size_t firstError = std::numeric_limits<std::size_t>::max();
    std::exception_ptr failure{};
  };

  static void runLane(Batch &batch, std::size_t lane) noexcept {
    withFrame(batch.frame, [&] {
      for (std::size_t i = lane; i < batch.items.size(); i += batch.stride) {
        try {
          batch.items[i].work(batch.items[i].instance);
        } catch (...) {
          auto error = std::current_exception();
          std::lock_guard lock(batch.errorMutex);
          if (i < batch.firstError) {
            batch.firstError = i;
            batch.failure.swap(error);
          }
        }
      }
    });
  }

  // One publication toggles all participating workers' bits. Each bit remains
  // outstanding until its worker acknowledges, even if narrower batches have
  // passed while an inactive worker was asleep.
  static constexpr unsigned groupWidth =
      std::numeric_limits<unsigned>::digits - 1;
  static constexpr unsigned parkedBit = 1u << groupWidth;
  struct alignas(64) Signal {
    std::atomic<unsigned> value{0};
  };

  static void waitForToggle(Signal &signal, unsigned bit, unsigned previous,
                            Clock::duration warm = {}) noexcept {
    const auto deadline = warm == Clock::duration::zero() ? Clock::time_point{}
                                                          : Clock::now() + warm;
    for (;;) {
      unsigned seen;
      for (unsigned spin = 0; spin < 2048; ++spin) {
        seen = signal.value.load(std::memory_order_acquire);
        if ((seen & bit) != previous)
          return;
#if defined(__i386__) || defined(__x86_64__)
        __builtin_ia32_pause();
#elif defined(__aarch64__) || defined(__arm__)
        asm volatile("yield");
#endif
      }
      if (warm != Clock::duration::zero() && Clock::now() < deadline)
        continue;
      if (!(seen & parkedBit) &&
          !signal.value.compare_exchange_strong(seen, seen | parkedBit,
                                                std::memory_order_acquire))
        continue;
      signal.value.wait(seen | parkedBit, std::memory_order_acquire);
    }
  }

  static void toggle(Signal &signal, unsigned bits) noexcept {
    // Each signal has one publisher. Waiters only set the parked bit.
    const auto prior =
        signal.value.load(std::memory_order_relaxed) & ~parkedBit;
    if (signal.value.exchange(prior ^ bits, std::memory_order_release) &
        parkedBit)
      signal.value.notify_all();
  }

  void publish(std::size_t count) noexcept {
    for (std::size_t group = 0; count; ++group) {
      const auto width = std::min<std::size_t>(count, groupWidth);
      toggle(groups_[group], (1u << width) - 1);
      count -= width;
    }
  }

  void workerLoop(std::size_t index) noexcept {
    const std::size_t lane = index - 1;
    const unsigned bit = 1u << (lane % groupWidth);
    Clock::duration warm{};
    for (unsigned previous = 0;; previous ^= bit) {
      waitForToggle(groups_[lane / groupWidth], bit, previous, warm);
      if (stop_)
        return;
      runLane(*batch_, index);
      warm = batch_->warm;
      toggle(completed_[lane], 1);
    }
  }

  // Threads start on the first batch that needs them and join on destruction.
  void startWorkers() {
    if (threads_.size() + 1 >= workers_)
      return;
    if (!groups_) {
      groups_ = std::make_unique<Signal[]>(1 + (workers_ - 2) / groupWidth);
      completed_ = std::make_unique<Signal[]>(workers_ - 1);
    }
    for (std::size_t lane = threads_.size() + 1; lane < workers_; ++lane)
      threads_.emplace_back([this, lane] { workerLoop(lane); });
  }

  void stopAndJoin() noexcept {
    if (!groups_)
      return;
    stop_ = true;
    publish(threads_.size());
    for (auto &thread : threads_)
      thread.join();
  }

  const std::size_t workers_;
  std::vector<std::thread> threads_;
  std::unique_ptr<Signal[]> groups_, completed_;
  std::mutex runMutex_;
  Batch *batch_ = nullptr;
  Clock::time_point previousDispatch_{};
  bool stop_ = false;
  std::mutex calibrationMutex_;
  std::map<std::size_t, double> dispatchNs_;
  double nsPerWord_ = 0;
};

} // namespace gfsim

#endif // GFSIM_WORKEXECUTOR_H
