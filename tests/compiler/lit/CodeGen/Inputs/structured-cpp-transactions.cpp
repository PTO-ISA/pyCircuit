// Inspect the originating Rule and the actual state owners around Xfer.
// The driver log independently checks what other Rules saw during Work.
#include <cstdio>

#ifdef TEST_ALIASES
#include "sources/example_sibling_aliases/bench/SiblingAliases.hpp"
using Model = example_sibling_aliases::bench::SiblingAliases;
#else
#include "sources/example_sibling_atomic/bench/SiblingAtomic.hpp"
using Model = example_sibling_atomic::bench::SiblingAtomic;
#endif

int main() {
  Model dut;
  for (unsigned pass = 0; pass < 2; ++pass) {
    if (pass)
      dut.Reset();
    for (unsigned k = 0; k < 4; ++k) {
      dut.Work();
      if (!dut.CanXfer())
        return 1;
#ifdef TEST_ALIASES
      const bool fire = dut.child_Relay.child_Stepper.fire_step_twice;
      const auto &shared = dut.child_shared;
      const auto *candidate = shared.next_count.accepted();
      if (!fire || !candidate || candidate->value() != 4 + 2 * k ||
          shared.state_count.value() != 2 + 2 * k)
        return 2;
      std::printf("reset=%u cycle=%u fire=%d shared=%u\n", pass, k, fire,
                  unsigned(candidate->value()));
      dut.Xfer();
      if (shared.state_count.value() != 4 + 2 * k ||
          dut.child_independent.state_count.value() != 2)
        return 3;
#else
      constexpr unsigned counts[] = {10, 13, 13, 16, 19};
      constexpr unsigned totals[] = {100, 110, 110, 120, 130};
      const bool fire = dut.child_Writer.fire_transfer;
      const auto &counter = dut.child_counter;
      const auto &ledger = dut.child_ledger;
      const auto *count = counter.next_count.accepted();
      const auto *total = ledger.next_total.accepted();
      const auto *phase = dut.next_phase.accepted();
      if (fire != (k != 1) || !phase || phase->value() != k + 1 ||
          counter.state_count.value() != counts[k] || ledger.state_total.value() != totals[k])
        return 2;
      // The late guard rejects both writes, including the earlier increment.
      if (bool(count) != fire || bool(total) != fire ||
          (fire && (count->value() != counts[k + 1] || total->value() != totals[k + 1])))
        return 3;
      dut.Xfer();
      std::printf("reset=%u cycle=%u fire=%d count=%u total=%u phase=%u\n",
                  pass, k, fire, unsigned(counter.state_count.value()),
                  unsigned(ledger.state_total.value()), unsigned(dut.state_phase.value()));
      if (counter.state_count.value() != counts[k + 1] ||
          ledger.state_total.value() != totals[k + 1] || dut.state_phase.value() != k + 1)
        return 4;
#endif
    }
  }
}
