// Test-only view of the generated types and root callbacks. The simulator
// still runs separately through its original main and event protocol.
#include "system.cpp"

#include <cstdlib>

namespace {
void check(bool condition, const char *why) {
  if (!condition) {
    std::cerr << why << '\n';
    std::exit(1);
  }
}

struct Sink final : pyc_model::ObservationSink {
  unsigned calls = 0;
  std::uint64_t payload = 0;
  void observe(unsigned site, std::uint64_t value) noexcept override {
    check(site == 0, "unexpected event site");
    ++calls;
    payload = value;
  }
};

void inspectCandidates() {
  Sink sink;
  pyc_root::Model model(&sink, 0);
  model.Reset();
  // The fourth Work is only a readback of the third Xfer.
  for (unsigned cycle = 0; cycle <= 3; ++cycle) {
    model.Work();
    check(model.CanXfer(), "one rejected Rule blocked the whole cycle");
    const auto old = model.result_inspect_0.value();
    const auto ticks = model.result_clockvalue_0.value();
    check(model.fire_inspect && old == (cycle ? 1u : 0u),
          "other transaction did not see committed count");
    check(model.fire_clockvalue && ticks == cycle,
          "independent tick lost or forwarded");
    if (cycle == 3)
      break;
    const auto &counter = model.child_counter;
    const auto &writer = model.child_writer;
    const bool &fire = writer.fire_step;
    const auto &candidate = counter.next_count.read(fire, counter.state_count);
    const bool written = candidate.value() == old + 1;
    const bool effective = counter.next_count.accepted() != nullptr;
    check(written && counter.state_count.value() == old, "missing or early increment");
    check(fire == (cycle == 0), "guard did not see its own earlier write");
    check(effective == fire, "rejected candidate accepted");
    if (fire)
      check(writer.result_step_0.value() == 1, "incorrect guarded result");
    check(sink.calls == 1 && sink.payload == 1, "wrong log or refused log staged");
    std::cout << "late cycle=" << cycle << " count=" << old
              << " candidate=" << candidate.value() << " written=" << written
              << " fire=" << fire << " effective=" << effective
              << " ticks=" << ticks << " logs=" << sink.calls << '\n';
    model.Xfer();
  }
  std::cout << "readback count=1 ticks=3\n";
}

void inspectLifecycle() {
  gfsim::ObservationSlots slots;
  check(slots.Configure(pyc_root::kDescriptors, 1), "configure slots");
  pyc_root::System system;
  pyc_root::RootAdapter root(system, slots);
  check(system.AttachObservations(slots) && system.AddModule(root), "attach root");
  system.Build();
  system.Reset();

  // Exercise the actual discard callbacks on a step that would have fired.
  // Flush the emptied buffers explicitly to expose any stale state or event.
  root.Work();
  root.DiscardNext();
  slots.DiscardNext();
  root.Xfer();
  slots.Xfer(1);
  check(system.cycle() == 0 && slots.Events().empty(), "discard leaked event or cycle");
  for (unsigned pass = 0; pass != 2; ++pass) {
    check(system.Step() == gfsim::SimStepResult::Running, "first Step failed");
    auto events = slots.Events();
    check(system.cycle() == 1 && events.size() == 1 && events.front().epoch == 1 &&
              events.front().value.bits == 1,
          "discard or reset leaked a count");
    check(system.Step() == gfsim::SimStepResult::Running && slots.Events().empty(),
          "refused operation published an event");
    system.Reset();
    check(system.cycle() == 0 && slots.Events().empty(), "reset leaked events");
  }
  std::cout << "discard retry=1 reset replay=1\n";
}
} // namespace

int main() {
  inspectCandidates();
  inspectLifecycle();
}
