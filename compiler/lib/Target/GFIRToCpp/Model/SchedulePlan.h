#ifndef PYCIRCUIT_GFIRTOCPP_SCHEDULEPLAN_H
#define PYCIRCUIT_GFIRTOCPP_SCHEDULEPLAN_H

#include "Target/GFIRToCpp/Analysis/WorkPartition.h"
#include "pycircuit/Analysis/GFIR/IndexedSchedule.h"
#include "mlir/Support/LogicalResult.h"
#include <compare>
#include <vector>

namespace mlir { class Operation; }
namespace acir::gfir { struct StructuredProgram; }

namespace acir::gfir_to_cpp {
// A step either produces a local result or transfers a field to a child.
// Only after scheduling can a complete sequence become one Struct copy.
struct Evaluation {
  unsigned field;
  mlir::Operation *child = nullptr;
  unsigned destination = 0;
  unsigned aggregateDepth = 0; // Drop this leaf suffix at both endpoints.
  auto operator<=>(const Evaluation &) const = default;
};

// One entry per shared segment. A parent can invoke a child segment through
// its immediate ownership edge. References never become ownership edges.
struct WorkSegment {
  std::vector<mlir::Operation *> rules;
  mlir::Operation *child = nullptr;
  unsigned childSegment = 0;
  std::vector<Evaluation> compute;
  // A merged segment runs these in order and has no work of its own.
  std::vector<WorkSegment> items;
  std::strong_ordering operator<=>(const WorkSegment &) const = default;
};

struct SchedulePlan {
  struct Step {
    unsigned owner;
    std::vector<unsigned> transactions;
    unsigned localSegment;
    unsigned rootSegment;
  };
  std::vector<Step> steps; // Interleaved calculations and transactions.
  // Indexed Work traverses groups, then coordinates, then the body in
  // order. Aliases perform no work. A contiguous batch of calculations
  // is attached to its first executable node, never split across loops.
  gfir::IndexedGraph indexedGraph;
  gfir::IndexedSchedule indexedSchedule;
  std::vector<std::vector<unsigned>> nodeSteps; // node -> indices in steps
  std::vector<std::vector<unsigned>> inputSlot; // Packed row fields share one input.
  std::vector<std::vector<bool>> checked; // Storage needs availability or a fault.
  std::vector<std::vector<bool>> live; // Fields demanded by any occurrence.
  std::vector<std::vector<WorkSegment>> segments; // indexed by definition
};

mlir::FailureOr<SchedulePlan>
buildSchedulePlan(const gfir::StructuredProgram &program,
                  MergePolicy policy = MergePolicy::LinearChain,
                  bool fuseLoops = true, bool batchChildren = false);
} // namespace acir::gfir_to_cpp
#endif
