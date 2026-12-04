#include "pycircuit_system.hpp"

#include <array>
#include <source_location>
#include <stdexcept>
#include <string>

template <unsigned Width> auto known(unsigned value) noexcept {
  using Bits = gfsim::Bits<Width>;
  return gfsim::wire<Bits>::known(Bits{value});
}

void require(bool condition,
             std::source_location where = std::source_location::current()) {
  if (!condition)
    throw std::runtime_error("observation differs at line " + std::to_string(where.line()));
}

#ifdef TEST_CONDITIONAL_OUTPUT
int main() {
  using Replay = pyc_dut::ObservedReplay;
  using Packet = Replay::Projection<0>;
  using Payload = Replay::Projection<1>;
  using Independent = Replay::Projection<2>;
  using Byte = gfsim::Bits<8>;
  std::array<pyc_dut::Inputs, 5> samples{};
  for (unsigned i = 0; i < samples.size(); ++i) {
    auto &sample = samples[i];
    sample.pyc_7079635f636c6b = known<1>(i == 1 || i == 2 || i == 4);
    sample.pyc_7079635f727374 = known<1>(0);
    sample.allow = known<1>(i == 2 || i == 3);
    sample.data = known<8>(0x31 + i);
  }
  samples[0].allow = decltype(samples[0].allow)::unknown();
  samples[2].data = decltype(samples[2].data)::fromPacked(gfsim::FourState<8>::highImpedance());
  samples[4].allow = decltype(samples[4].allow)::unknown();

  Replay replay;
  const std::array<std::size_t, 2> unorderedRows{1, 0};
  std::array<Packet::Record, 2> rejected{};
  rejected[0].epoch = rejected[1].epoch = 99;
  bool rejectedSchedule = false;
  try {
    replay.run(samples, Packet{unorderedRows, rejected});
  } catch (const std::invalid_argument &) {
    rejectedSchedule = true;
  }
  require(rejectedSchedule && rejected[0].epoch == 99 && rejected[1].epoch == 99);

  const std::array<std::size_t, 5> rows{0, 1, 2, 3, 4};
  std::array<Packet::Record, 5> packets{};
  std::array<Payload::Record, 5> payloads{};
  std::array<Independent::Record, 5> independent{};
  packets.back().epoch = payloads.back().epoch = independent.back().epoch = 99;
  const auto result = replay.run(samples, Packet{rows, packets}, Payload{rows, payloads},
                                 Independent{rows, independent});
  require(result.completedSamples == 4 && result.status == gfsim::SimStepResult::Failed);
  require(replay.failureInfo().phase == gfsim::SimFailurePhase::Check);
  const auto available = [](const auto &record, bool expected) {
    return record.available.isFullyKnown() && record.available.value().toBool() == expected;
  };
  for (unsigned i = 0; i < result.completedSamples; ++i) {
    require(packets[i].epoch == i + 1 && payloads[i].epoch == i + 1 &&
            independent[i].epoch == i + 1);
    require(available(packets[i], i >= 2) && available(payloads[i], i >= 2));
    require(available(independent[i], true) && independent[i].value.isFullyKnown() &&
            independent[i].value.value() == Byte{i >= 2 ? 1u : 0u});
  }
  require(payloads[2].value.zMask() == Byte::ones());
  require(payloads[3].value.isFullyKnown() && payloads[3].value.value() == Byte{0x34});
  require(packets.back().epoch == 99 && payloads.back().epoch == 99 &&
          independent.back().epoch == 99);
}
#else
int main() {
  using Replay = pyc_dut::ObservedReplay;
  using Boundary = Replay::Projection<0, 60, 8>;
  using Whole = Replay::Projection<0>;
  using Byte = gfsim::Bits<8>;
  const auto mixed = gfsim::FourState<8>::fromMasks(Byte{0xbd}, Byte{0xe7}, Byte{0x10});

  pyc_dut::Inputs input{};
  input.ga = known<8>(0);
  input.gb = known<8>(0);
  input.addr = known<1>(0);
  input.chunk = decltype(input.chunk)::fromPacked(mixed);
  input.pyc_7079635f636c6b = known<1>(0);
  input.pyc_7079635f727374 = known<1>(0);
  std::array samples{input, input, input, input};
  samples[1].pyc_7079635f636c6b = known<1>(1);
  samples[3].pyc_7079635f636c6b = known<1>(1);
  samples[3].pyc_7079635f727374 = decltype(input.pyc_7079635f727374)::unknown();

  const std::array<std::size_t, 3> boundaryRows{1, 2, 3};
  const std::array<std::size_t, 1> wholeRows{2};
  std::array<Boundary::Record, 3> boundary{};
  std::array<Whole::Record, 1> whole{};
  Replay replay;
  const auto result = replay.run(samples, Boundary{boundaryRows, boundary}, Whole{wholeRows, whole});
  require(result.completedSamples == 3 && result.status == gfsim::SimStepResult::Failed);
  require(replay.failureInfo().phase != gfsim::SimFailurePhase::None);
  require(boundary[0].epoch == 2 && boundary[0].value.value() == Byte{0x4b});
  require(boundary[1].epoch == 3 && boundary[1].value.value() == mixed.value() &&
          boundary[1].value.knownMask() == mixed.knownMask() &&
          boundary[1].value.zMask() == mixed.zMask());
  require(boundary[1].available.isFullyKnown() && boundary[1].available.value().toBool());
  require(boundary[2].epoch == 0);
  require(whole[0].epoch == 3 &&
          pyc_behavior::slice<8>(whole[0].value, 60).knownMask() == mixed.knownMask() &&
          pyc_behavior::slice<8>(whole[0].value, 60).zMask() == mixed.zMask());

  replay.reset();
  boundary = {};
  const std::array<std::size_t, 1> first{0};
  const auto retried = replay.run(std::span(samples).first(1),
                                  Boundary{first, std::span(boundary).first(1)});
  require(retried.completedSamples == 1 && retried.status == gfsim::SimStepResult::Running);
  require(boundary[0].epoch == 1 && boundary[0].value.value() == Byte{0x4b});
}
#endif
