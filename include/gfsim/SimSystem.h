#ifndef GFSIM_SIMSYSTEM_H
#define GFSIM_SIMSYSTEM_H

#include "gfsim/ObservationSlot.h"
#include "gfsim/SimModule.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <string_view>
#include <vector>

namespace gfsim {

enum class SimSystemState { PreBuild, Built, Ready, Failed };
enum class SimStepResult { InvalidState, Running, Quiescent, Failed };
enum class SimFailurePhase { None, Build, Evaluate, Check, Drive, Xfer };

struct SimWindowResult {
  std::size_t completedSamples;
  SimStepResult status;
  // Closed generated replay reports fully committed cycles served from a preview.
  std::size_t previewedCycles = 0;
};

struct SimFailureInfo {
  SimFailurePhase phase = SimFailurePhase::None;
  std::string_view code;
  std::string_view message;
  std::string_view instance;
  std::string_view sourceJson;
  std::string_view checkIdJson;
};

class SimSystem {
public:
  virtual ~SimSystem() = default;

  bool AttachObservations(ObservationSlots &observations) noexcept {
    if (state_ != SimSystemState::PreBuild || observations_)
      return false;
    observations_ = &observations;
    return true;
  }

  bool HasObservations(const ObservationSlots &observations) const noexcept {
    return observations_ == &observations;
  }

  // Register a top-level module. Its nested children are reached through the
  // parent's callbacks, not additional entries in this system list.
  bool AddModule(SimModule &module) {
    if (state_ != SimSystemState::PreBuild ||
        std::find(roots_.begin(), roots_.end(), &module) != roots_.end())
      return false;
    roots_.push_back(&module);
    return true;
  }

  bool OwnsOnly(const SimModule &module) const noexcept {
    return roots_.size() == 1 && roots_.front() == &module;
  }

  void Build() {
    if (state_ != SimSystemState::PreBuild)
      return;
    try {
      for (SimModule *module : roots_)
        module->Build();
      if (!FinalizeBuild()) {
        fail(SimFailurePhase::Build);
        return;
      }
      buildCompleted_ = true;
      state_ = SimSystemState::Built;
    } catch (...) {
      fail(SimFailurePhase::Build);
    }
  }

  SimStepResult Step() {
    const auto status = Evaluate();
    return status == SimStepResult::Running ? Commit() : status;
  }

  // A successful evaluation freezes one set of proposals. Only Commit may
  // publish them. A second evaluation must not overwrite a pending sample.
  SimStepResult Evaluate() {
    const auto status = canStartCycle(/*reset=*/false);
    if (status != SimStepResult::Running)
      return status;
    try {
      for (SimModule *module : roots_)
        module->Work();
    } catch (...) {
      fail(SimFailurePhase::Evaluate);
      return SimStepResult::Failed;
    }
    pending_ = true;
    return SimStepResult::Running;
  }

  bool HasPendingStep() const noexcept { return pending_; }

  SimStepResult Commit() noexcept {
    if (state_ == SimSystemState::Failed)
      return SimStepResult::Failed;
    if (!pending_)
      return SimStepResult::InvalidState;
    return Xfer();
  }

  void Discard() noexcept {
    if (pending_)
      discardAll();
  }

  // A synchronous reset advances time even when every root is idle.
  // Unlike Reset(), it is subject to the normal whole-system commit checks.
  SimStepResult ResetCycle() noexcept {
    const auto status = canStartCycle(/*reset=*/true);
    if (status != SimStepResult::Running)
      return status;
    stageReset();
    return Xfer();
  }

  // Both callbacks receive the zero-based sample index. Sample observes the
  // successful Step after the whole system has committed it.
  template <class Drive, class Sample>
  SimWindowResult Replay(std::size_t samples, Drive &&drive, Sample &&sample) {
    if (state_ == SimSystemState::Failed)
      return {0, SimStepResult::Failed};
    if (state_ != SimSystemState::Ready || pending_)
      return {0, SimStepResult::InvalidState};

    for (std::size_t index = 0; index < samples; ++index) {
      drive(index);
      const auto status = Step();
      if (status != SimStepResult::Running)
        return {index, status};
      sample(index);
    }
    return {samples, SimStepResult::Running};
  }

  void Reset() noexcept {
    if (state_ != SimSystemState::Built && state_ != SimSystemState::Ready &&
        !(state_ == SimSystemState::Failed && buildCompleted_))
      return;

    stageReset();
    for (SimModule *module : roots_)
      module->Xfer();
    if (observations_)
      observations_->Reset();
    cycle_ = 0;
    failureInfo_ = {};
    state_ = SimSystemState::Ready;
  }

  void ReportStat() {
    for (SimModule *module : roots_)
      module->ReportStat();
  }

  SimSystemState state() const noexcept { return state_; }
  std::uint64_t cycle() const noexcept { return cycle_; }
  SimFailureInfo failureInfo() const noexcept { return failureInfo_; }

protected:
  virtual bool FinalizeBuild() noexcept { return true; }
  virtual bool Precheck() noexcept = 0;
  virtual SimFailureInfo DescribeFailure(SimFailurePhase phase) const noexcept {
    switch (phase) {
    case SimFailurePhase::Build:
      return {phase, "runtime_failure", "model Build failed", {}, {}, {}};
    case SimFailurePhase::Evaluate:
      return {phase, "runtime_failure", "model evaluation failed", {}, {}, {}};
    case SimFailurePhase::Check:
      return {phase, "runtime_failure", "model check failed", {}, {}, {}};
    case SimFailurePhase::Drive:
      return {phase, "runtime_failure", "model drive failed", {}, {}, {}};
    case SimFailurePhase::Xfer:
      return {phase, "runtime_failure", "model transfer failed", {}, {}, {}};
    case SimFailurePhase::None:
      return {};
    }
    return {};
  }

private:
  SimStepResult canStartCycle(bool reset) noexcept {
    if (state_ == SimSystemState::Failed)
      return SimStepResult::Failed;
    if (state_ != SimSystemState::Ready || pending_)
      return SimStepResult::InvalidState;
    if (!reset) {
      bool hasWork = false;
      for (const SimModule *module : roots_)
        hasWork |= module->HasWork();
      if (!hasWork)
        return SimStepResult::Quiescent;
    }
    if (cycle_ == std::numeric_limits<std::uint64_t>::max()) {
      fail(SimFailurePhase::Evaluate);
      return SimStepResult::Failed;
    }
    return SimStepResult::Running;
  }

  void stageReset() noexcept {
    discardAll();
    for (SimModule *module : roots_)
      module->Reset();
  }

  SimStepResult Xfer() noexcept {
    // Check the complete system before any root or nested child commits state.
    bool accepted = Precheck();
    for (const SimModule *module : roots_)
      accepted &= module->CanXfer();
    if (observations_)
      accepted &= observations_->Precommit(cycle_);
    if (!accepted) {
      fail(SimFailurePhase::Check);
      return SimStepResult::Failed;
    }
    for (SimModule *module : roots_)
      module->Xfer();
    ++cycle_;
    if (observations_)
      observations_->Xfer(cycle_);
    pending_ = false;
    return SimStepResult::Running;
  }

  void discardAll() noexcept {
    pending_ = false;
    for (SimModule *module : roots_)
      module->DiscardNext();
    if (observations_)
      observations_->DiscardNext();
  }

  void fail(SimFailurePhase phase) noexcept {
    failureInfo_ = DescribeFailure(phase);
    discardAll();
    state_ = SimSystemState::Failed;
  }

  std::vector<SimModule *> roots_;
  ObservationSlots *observations_ = nullptr;
  SimSystemState state_ = SimSystemState::PreBuild;
  std::uint64_t cycle_ = 0;
  bool buildCompleted_ = false;
  bool pending_ = false;
  SimFailureInfo failureInfo_;
};

} // namespace gfsim

#endif // GFSIM_SIM_SYSTEM_H
