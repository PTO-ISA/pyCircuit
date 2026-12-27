// SPDX-License-Identifier: BSD-3-Clause
#include "Analysis/GFIR/TransactionAnalysis.h"
#include "llvm/ADT/STLExtras.h"
#include <algorithm>

using namespace mlir;

namespace acir::gfir {
namespace {

using Path = analysis::Conditions::Id;

// An opposite branch in another lane need not be exclusive. Compare the
// actual predicate locations, including the shared scalar broadcast case.
bool disjoint(const TransactionAnalysis &analysis, Path a, unsigned laneA,
              Path b, unsigned laneB) {
  llvm::SmallDenseMap<std::pair<unsigned, unsigned>, bool, 4> required;
  auto contradictory = [&](Path path, unsigned lane) {
    while (path) {
      const auto &term = analysis.conditions.term(path);
      auto [atom, positive] = term.literal;
      unsigned source = lane;
      if (auto it = analysis.projections.find(atom); it != analysis.projections.end()) {
        auto &map = it->second;
        atom = map.source;
        source = map.lanes.empty() ? 0 : map.lanes[lane];
      }
      auto [it, fresh] = required.try_emplace({atom, source}, positive);
      if (!fresh && it->second != positive)
        return true;
      path = term.parent;
    }
    return false;
  };
  return contradictory(a, laneA) || contradictory(b, laneB);
}

unsigned pathLength(const WriteRegion &region) {
  return (region.fields ? region.fields.size() : 0) +
         (region.rowFields ? region.rowFields.size() : 0);
}

} // namespace

void DriverConflict::describe(InFlightDiagnostic &diagnostic) const {
  if (indexed)
    diagnostic << " (origin lanes " << firstLane << " and " << secondLane
               << ", target lane " << targetLane << ")";
}

// Keep a single representative for a shared identity mapping. Otherwise
// bucket accesses by actual destination, never the product of both domains.
// Count candidates before applying exclusion: a later guard can still fail.
LogicalResult checkDrivers(const StructuredHierarchy &hierarchy, TransactionAnalysis &analysis,
                           ac::detail::SourceCheckBudget &budget, ArrayRef<PhysicalDriver> drivers,
                           unsigned &capacity, uint64_t &comparisons,
                           llvm::function_ref<LogicalResult(DriverConflict)> conflict) {
  auto &txs = analysis.transactions;
  auto effect = [&](const PhysicalDriver &d) -> const BoundEffect & {
    return txs[d.transaction].effects[d.step];
  };
  capacity = drivers.empty() ? 0 : 1;
  if (drivers.empty() || (drivers.size() == 1 && effect(drivers.front()).lanes.empty()))
    return success();
  auto &conditions = analysis.conditions;
  bool indexed = llvm::any_of(drivers, [&](const PhysicalDriver &d) {
    return !effect(d).lanes.empty();
  });
  // A scalar writer can still test a predicate captured from an array.
  // Conversely, unrelated mapped predicates must not expand this resource.
  if (!indexed && !analysis.projections.empty()) {
    for (auto &driver : drivers) {
      auto path = driver.condition;
      if (failed(budget.debit(conditions.term(path).length, effect(driver).site)))
        return failure();
      for (; path; path = conditions.term(path).parent) {
        auto it = analysis.projections.find(conditions.term(path).literal.atom);
        if (it != analysis.projections.end() && !it->second.lanes.empty()) {
          indexed = true;
          break;
        }
      }
      if (indexed)
        break;
    }
  }
  struct Bucket {
    SmallVector<std::pair<unsigned, unsigned>, 1> sites; // (driver, origin lane)
    unsigned writers = 0;
  };
  llvm::SmallDenseMap<unsigned, Bucket, 2> buckets;
  for (auto [index, a] : llvm::enumerate(drivers)) {
    auto &write = effect(a);
    unsigned count = indexed ? hierarchy.lanes(txs[a.transaction].originOccurrence) : 1;
    if (indexed && failed(budget.debit(count, write.site)))
      return failure();
    for (unsigned i = 0; i < count; ++i) {
      unsigned destination = write.lane(i);
      auto &bucket = buckets[destination];
      bool newWriter = true;
      for (auto [prior, j] : bucket.sites) {
        auto &b = drivers[prior];
        if (a.transaction == b.transaction && i == j) {
          newWriter = false;
          // Successive writes merge in the same transaction. Queue and
          // Memory cannot drive the same port twice, even in one Rule.
          if (a.region) {
            if (!indexed || bucket.writers == 1)
              break; // Only same-writer entries remain.
            if (failed(budget.debit(1, write.site)))
              return failure();
            continue;
          }
        }
        ++comparisons;
        uint64_t cost = 1 + (a.region ? pathLength(*a.region) + pathLength(*b.region) : 0);
        if (failed(budget.debit(cost, write.site)))
          return failure();
        if (a.region && a.region->disjoint(*b.region))
          continue;
        if (failed(budget.debit(uint64_t(conditions.term(a.condition).length) +
                                conditions.term(b.condition).length, write.site)))
          return failure();
        if (indexed ? disjoint(analysis, a.condition, i, b.condition, j)
                    : conditions.disjoint(a.condition, b.condition).has_value())
          continue;
        return conflict({prior, unsigned(index), j, i, destination, indexed});
      }
      bucket.sites.emplace_back(index, i);
      if (newWriter)
        capacity = std::max(capacity, ++bucket.writers);
    }
  }
  return success();
}

} // namespace acir::gfir
