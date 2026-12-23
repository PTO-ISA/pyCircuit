// SPDX-License-Identifier: BSD-3-Clause
#ifndef PYCIRCUIT_ANALYSIS_GFIR_DEPENDENCIES_H
#define PYCIRCUIT_ANALYSIS_GFIR_DEPENDENCIES_H

#include "pycircuit/Analysis/GFIR/IndexedSchedule.h"
#include "pycircuit/Analysis/GFIR/Queues.h"
#include "llvm/ADT/BitVector.h"
#include "llvm/ADT/SmallVector.h"
#include <optional>
#include <vector>

namespace acir::gfir {

/// Same-cycle facts for a bound hierarchy. A node denotes either the final
/// decision of one originating Rule or a field of an SSA value in an actual
/// instance. Method effects belong to their caller's node. No Work partition,
/// C++ layout, callback or execution-time traversal is part of these facts.
struct ProgramDependencies {
  struct Node {
    unsigned owner;
    /// Index in StructuredDefinition::wires. Absent for a transaction.
    std::optional<unsigned> field;
    llvm::SmallVector<unsigned, 2> inputs;
  };
  /// Transaction IDs form the prefix. The remaining nodes are interned only
  /// from live roots. Incoming edges include final pop -> downstream ready.
  std::vector<Node> nodes;
  struct Source {
    unsigned from, to;
    QueueDependency::Reason reason;
  };
  std::vector<Source> sources;
  /// Rule-local projections of captured Structs, indexed by result. Empty
  /// means this intermediate is only projected further and need not exist.
  llvm::DenseMap<mlir::Value, llvm::SmallVector<unsigned, 2>> projections;
  /// For a construction, each node represents one operation in a domain.
  /// order is then a projection of the schedule bodies (not an execution
  /// order over fully expanded instances). Recurrences require the axes.
  std::optional<IndexedGraph> indexedGraph;
  IndexedSchedule indexedSchedule;
  std::vector<unsigned> order;
};

/// Reorder a consumer's grouped values using the same edges. group[i] is
/// the representative node, owner[i] is a locality hint, never a constraint.
mlir::FailureOr<std::vector<unsigned>>
orderMaterializations(const StructuredProgram &program, llvm::ArrayRef<unsigned> group,
                      llvm::ArrayRef<unsigned> owner,
                      IndexedGraph *indexedGraph = nullptr,
                      IndexedSchedule *indexedSchedule = nullptr);

/// Fields that can carry an absent Rule result or a failed lookup. With
/// the same grouping as orderMaterializations only representatives are set.
llvm::BitVector fieldsRequiringStatus(const StructuredProgram &program,
                                      llvm::ArrayRef<unsigned> group = {});

/// Optional transitive projection for the human-readable schedule report.
mlir::FailureOr<std::vector<QueueDependency>>
projectRuleEdges(const StructuredProgram &program);

} // namespace acir::gfir
#endif
