#include "pycircuit_system.hpp"
#ifdef PYC_TEST_PARALLEL_DISPATCH
#include "batch_probe.hpp"
#endif

#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <string>
#include <string_view>

#ifndef PYC_PARALLEL_ROUNDS
#define PYC_PARALLEL_ROUNDS 1
#endif

namespace {
using Word = decltype(pyc_root::old_left);
using Byte = gfsim::wire<gfsim::Bits<8>>;
using Bit = gfsim::wire<gfsim::Bits<1>>;
using Status = gfsim::SimStepResult;
using Phase = gfsim::SimFailurePhase;

void require(bool expected, std::string_view message) {
  if (!expected) {
    std::cerr << message << '\n';
    std::abort();
  }
}

template <unsigned Width> auto known(std::uint64_t value) {
  return gfsim::wire<gfsim::Bits<Width>>::known(gfsim::Bits<Width>{value});
}

template <typename Value>
void masks(const Value &actual, const Value &expected, std::string_view message) {
  const auto &a = actual.packed();
  const auto &b = expected.packed();
  require(a.value() == b.value() && a.knownMask() == b.knownMask() &&
          a.zMask() == b.zMask(), message);
}

struct Sample {
  unsigned left = 5;
  unsigned right = 11;
  Bit guardLeft = known<1>(true);
  Bit guardRight = known<1>(true);
  Byte tagLeft = Byte::fromPacked(
      gfsim::FourState<8>::fromMasks(gfsim::Bits<8>{0x81}, gfsim::Bits<8>{0xc3}, gfsim::Bits<8>{0x10}));
  Byte tagRight = Byte::fromPacked(
      gfsim::FourState<8>::fromMasks(gfsim::Bits<8>{0x24}, gfsim::Bits<8>{0x3c}, gfsim::Bits<8>{0x40}));
  Bit faultLeft = known<1>(false);
  Bit faultRight = known<1>(false);
};

void drive(pyc_root &root, bool high, const Sample &sample, bool reset = false) {
  root.pyc_7079635f636c6b = known<1>(high);
  root.pyc_7079635f727374 = known<1>(reset);
  root.mix_left = known<Word::width>(sample.left);
  root.mix_right = known<Word::width>(sample.right);
  root.guard_left = sample.guardLeft;
  root.guard_right = sample.guardRight;
  root.tag_left = sample.tagLeft;
  root.tag_right = sample.tagRight;
  root.fault_left = sample.faultLeft;
  root.fault_right = sample.faultRight;
}

struct State {
  std::uint64_t left = 0;
  std::uint64_t right = 0;

  static std::uint64_t transform(std::uint64_t prev, std::uint64_t mix) {
    prev += mix;
    for (unsigned i = 0; i < PYC_PARALLEL_ROUNDS; ++i)
      prev = (prev + mix) ^ mix;
    return gfsim::Bits<Word::width>{prev}.word(0);
  }

  State advance(const Sample &s) const { return {transform(right, s.left), transform(left, s.right)}; }
  void verify(const pyc_root &root, const Sample &sample) const {
    masks(root.old_left, known<Word::width>(left), "old left");
    masks(root.old_right, known<Word::width>(right), "old right");
    const auto next = advance(sample);
    masks(root.next_left, known<Word::width>(next.left), "prepared left");
    masks(root.next_right, known<Word::width>(next.right), "prepared right");
  }
};

void availability(const pyc_root &root, const Sample &sample, bool left, bool right) {
  masks(root.pyc_5f5f7079635f76616c69645f6f75745f34, known<1>(left), "left availability");
  masks(root.pyc_5f5f7079635f76616c69645f6f75745f35, known<1>(right), "right availability");
  if (left)
    masks(root.out_left, sample.tagLeft, "left available payload");
  if (right)
    masks(root.out_right, sample.tagRight, "right available payload");
}

void prepared(pyc_root &root, const State &state, bool high, const Sample &sample,
              bool left, bool right) {
  drive(root, high, sample);
  root.Work();
  state.verify(root, sample);
  availability(root, sample, left, right);
  gfsim::SimFailureInfo failure;
  require(root.pyc_validate_checks(failure), "accepted Work has failed Check");
}

void evaluating(pyc_root &root, const Sample &sample, std::string_view source) {
  drive(root, true, sample);
  try {
    root.Work();
  } catch (const gfsim::FourStateViolation &failure) {
    require(std::string_view(failure.what()).starts_with(source), "different first Evaluate failure");
    root.Xfer(); // Work itself must have discarded each sibling proposal.
    return;
  }
  require(false, "expected an Evaluate exception");
}

void direct(gfsim::WorkExecutor &executor) {
  pyc_root root("feedback", &executor);
  Sample sample;
  drive(root, false, sample);
  root.Reset();
  root.Xfer();

  State state;
  prepared(root, state, false, sample, true, true);
  root.Xfer();
  prepared(root, state, true, sample, true, true);
  auto replacement = sample;
  replacement.left = 17;
  replacement.right = 7;
  replacement.guardLeft = known<1>(false);
  replacement.tagRight = Byte::fromPacked(gfsim::FourState<8>::highImpedance());
  prepared(root, state, true, replacement, false, true);
  root.Xfer();
  state = state.advance(replacement);

  prepared(root, state, true, sample, true, true);
  root.Xfer(); // A held clock publishes no second update.
  prepared(root, state, false, sample, true, true);
  root.Xfer();

  auto failing = sample;
  failing.faultLeft = Bit::fromPacked(gfsim::FourState<1>::unknown());
  evaluating(root, failing, "sync_mem");
  failing.faultRight = Bit::fromPacked(gfsim::FourState<1>::highImpedance());
  evaluating(root, failing, "fifo");
  failing.faultLeft = known<1>(false);
  evaluating(root, failing, "fifo");

  auto guardFailure = sample;
  guardFailure.guardLeft = Bit::fromPacked(gfsim::FourState<1>::highImpedance());
  guardFailure.guardRight = Bit::fromPacked(gfsim::FourState<1>::unknown());
  drive(root, true, guardFailure);
  root.Work();
  state.verify(root, guardFailure);
  gfsim::SimFailureInfo failure;
  require(!root.pyc_validate_checks(failure) && failure.phase == Phase::Check &&
          failure.code == "source_check_failed" && failure.instance == "feedback.first" &&
          !failure.checkIdJson.empty(), "different first guard Check");
  std::cout << failure.instance << ' ' << failure.checkIdJson << '\n';
  root.DiscardNext();
  root.Xfer();

  prepared(root, state, true, sample, true, true);
  root.Xfer(); // Retry the same rising level with corrected inputs.
  state = state.advance(sample);
  prepared(root, state, false, sample, true, true);
  root.Xfer();
}

class System final : public gfsim::SimSystem {
public:
  System(pyc_root &earlier, pyc_root &later) : earlier_(earlier), later_(later) {}

private:
  bool Precheck() noexcept override {
    failure_ = {};
    return earlier_.pyc_validate_checks(failure_) && later_.pyc_validate_checks(failure_);
  }
  gfsim::SimFailureInfo DescribeFailure(Phase phase) const noexcept override {
    if (phase == Phase::Check && !failure_.code.empty())
      return failure_;
    return gfsim::SimSystem::DescribeFailure(phase);
  }
  pyc_root &earlier_;
  pyc_root &later_;
  gfsim::SimFailureInfo failure_{};
};

void atomicStep(gfsim::WorkExecutor &executor, bool evaluation) {
  pyc_root earlier("earlier", &executor);
  pyc_root failing("failing", &executor);
  System system(earlier, failing);
  require(system.AddModule(earlier) && system.AddModule(failing), "register both roots");
  const Sample good;
  drive(earlier, false, good);
  drive(failing, false, good);
  system.Build();
  system.Reset();
  require(system.Step() == Status::Running && system.cycle() == 1, "initial Step");

  auto bad = good;
  if (evaluation)
    bad.faultRight = Bit::fromPacked(gfsim::FourState<1>::unknown());
  else {
    bad.guardLeft = Bit::fromPacked(gfsim::FourState<1>::unknown());
    bad.guardRight = Bit::fromPacked(gfsim::FourState<1>::highImpedance());
  }
  drive(earlier, true, good);
  drive(failing, true, bad);
  require(system.Step() == Status::Failed && system.cycle() == 1, "failed Step advanced");
  const auto failure = system.failureInfo();
  if (evaluation)
    require(failure.phase == Phase::Evaluate && failure.code == "runtime_failure", "Evaluate phase");
  else
    require(failure.phase == Phase::Check && failure.instance == "failing.first", "Check phase");

  for (auto *root : {&earlier, &failing}) {
    root->Xfer();
    prepared(*root, {}, true, good, true, true);
  }
  require(system.Step() == Status::Failed && system.cycle() == 1, "failure latch");
  system.Reset();
  require(system.Step() == Status::Running && system.cycle() == 1, "Reset did not recover");
}
} // namespace

int main(int argc, char **argv) {
  require(argc == 2, "expected worker count");
  gfsim::WorkExecutor executor(std::stoul(argv[1]));
  direct(executor);
  atomicStep(executor, true);
  atomicStep(executor, false);
#ifdef PYC_TEST_PARALLEL_DISPATCH
  require((batch_probe::workerCalls != 0) == (executor.workers() > 1),
          "worker callbacks");
  if (executor.workers() > 1)
    require(batch_probe::reversedFailures != 0, "no reversed sibling failures");
#endif
}
