#include "system.cpp"

#include <cstdlib>

namespace {
void check(bool condition, const char *why) {
  if (!condition) {
    std::cerr << why << '\n';
    std::exit(1);
  }
}
} // namespace

int main() {
  pyc_root::Model model;
  model.Reset();
  // The third Work observes the second commit without performing a third Xfer.
  for (unsigned cycle = 0; cycle <= 2; ++cycle) {
    model.Work();
    check(model.CanXfer(), "unavailable offer blocked the whole cycle");
    const auto ticks = model.result_advance_0.value();
    const auto held = model.result_inspect_0.value();
    check(model.fire_advance && ticks == cycle,
          "independent counter failed to advance");
    check(model.fire_inspect && held == (cycle ? 1u : 0u),
          "untaken branch overwrote held");
    if (cycle == 2) {
      std::cout << "readback ticks=" << ticks << " held=" << held << '\n';
      break;
    }
    const auto &producer = model.child_producer;
    const bool available = producer.fire_consume;
    check(available == (cycle != 0), "invalid or unavailable zero result");
    check(producer.fire_offer == available, "offer guard mismatch");
    const bool written = model.next_held.accepted() != nullptr;
    check(written == (cycle == 0), "incorrect conditional write");
    std::cout << "zero cycle=" << cycle << " available=" << available;
    if (available) {
      check(producer.result_consume_0.value() == 0, "valid payload must be zero");
      std::cout << " data=" << producer.result_consume_0.value();
    }
    std::cout << " ticks=" << ticks << " held_written=" << written << '\n';
    model.Xfer();
  }
}
