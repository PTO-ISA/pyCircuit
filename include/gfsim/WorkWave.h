#ifndef GFSIM_WORKWAVE_H
#define GFSIM_WORKWAVE_H

#include "gfsim/SimSystem.h"
#include "gfsim/WorkExecutor.h"

#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdlib>
#include <exception>
#include <mutex>
#include <thread>
#include <utility>
#include <vector>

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

// Resident threads for waves of borrowed WorkItems. Threads start on the
// first parallel wave and the calling thread takes part in the work.
class WavePool {
public:
  explicit WavePool(unsigned workers = 1) : workers_(workers ? workers : 1) {}
  ~WavePool() {
    stop_.store(true, std::memory_order_release);
    epoch_.fetch_add(1, std::memory_order_release);
    for (auto &thread : threads_)
      thread.join();
  }
  WavePool(const WavePool &) = delete;
  WavePool &operator=(const WavePool &) = delete;

  unsigned workers() const noexcept { return workers_; }
  static void runInline(std::span<const WorkItem> items) {
    for (const auto &item : items)
      item.work(item.instance);
  }
  // Every item runs once; the first failure is rethrown after the wave.
  void run(std::span<const WorkItem> items) {
    if (items.empty())
      return;
    if (workers_ <= 1 || items.size() <= 1) {
      runInline(items);
      return;
    }
    std::lock_guard lock(runMutex_);
    if (!started_) {
      threads_.reserve(workers_ - 1);
      for (unsigned i = 1; i < workers_; ++i)
        threads_.emplace_back([this] { worker(); });
      started_ = true;
    }
    items_ = items;
    next_.store(0, std::memory_order_relaxed);
    done_.store(0, std::memory_order_relaxed);
    failed_.store(false, std::memory_order_relaxed);
    error_ = {};
    epoch_.fetch_add(1, std::memory_order_release);
    execute();
    unsigned spins = 0;
    while (done_.load(std::memory_order_acquire) < workers_ - 1) {
      if (++spins < 512) {
#if defined(__x86_64__) || defined(__i386__)
        __builtin_ia32_pause();
#endif
      } else {
        std::this_thread::yield();
      }
    }
    items_ = {};
    if (failed_.load(std::memory_order_acquire)) {
      std::lock_guard errorLock(errorMutex_);
      std::rethrow_exception(error_);
    }
  }

private:
  void execute() noexcept {
    for (;;) {
      const unsigned index = next_.fetch_add(1, std::memory_order_relaxed);
      if (index >= items_.size())
        return;
      try {
        items_[index].work(items_[index].instance);
      } catch (...) {
        std::lock_guard lock(errorMutex_);
        if (!failed_.exchange(true, std::memory_order_acq_rel))
          error_ = std::current_exception();
      }
    }
  }
  void worker() {
    unsigned seen = 0;
    unsigned spins = 0;
    auto lastWork = std::chrono::steady_clock::now();
    for (;;) {
      if (stop_.load(std::memory_order_acquire))
        return;
      if (epoch_.load(std::memory_order_acquire) == seen) {
        const auto idle = std::chrono::steady_clock::now() - lastWork;
        if (idle > std::chrono::microseconds(200)) {
          std::this_thread::sleep_for(std::chrono::microseconds(20));
          spins = 0;
        } else if (++spins < 64) {
#if defined(__x86_64__) || defined(__i386__)
          __builtin_ia32_pause();
#endif
        } else {
          std::this_thread::yield();
        }
        continue;
      }
      seen = epoch_.load(std::memory_order_acquire);
      execute();
      done_.fetch_add(1, std::memory_order_release);
      lastWork = std::chrono::steady_clock::now();
      spins = 0;
    }
  }

  unsigned workers_ = 1;
  bool started_ = false;
  std::vector<std::thread> threads_;
  std::atomic<bool> stop_{false};
  std::atomic<unsigned> epoch_{0};
  std::atomic<unsigned> next_{0};
  std::atomic<unsigned> done_{0};
  std::atomic<bool> failed_{false};
  std::span<const WorkItem> items_;
  std::mutex runMutex_;
  std::mutex errorMutex_;
  std::exception_ptr error_{};
};

} // namespace gfsim

#endif // GFSIM_WORKWAVE_H
