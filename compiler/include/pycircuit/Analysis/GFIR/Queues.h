#ifndef PYCIRCUIT_ANALYSIS_GFIR_QUEUES_H
#define PYCIRCUIT_ANALYSIS_GFIR_QUEUES_H

#include "pycircuit/Analysis/GFIR/Transactions.h"

namespace acir::gfir {

enum class StructuredFifoAccess { RawIn, RawOut, Status, In, Out, View };

/// Access IDs in this record index QueueAnalysis::accesses. Raw handshakes
/// and status queries are graph calls without a transaction or a fire bit.
struct BoundQueue {
  ResourceKey resource;
  unsigned fifo; // StructuredClocked::fifos in the owner's definition.
  bool downstreamPop;
  std::vector<unsigned> pushes, pops, peeks;
  std::vector<mlir::Operation *> graphCalls;
  unsigned pushCapacity = 0;
};

/// Check only at a reached access, in order. The Rule still has to pass
/// every subsequent check before any resource or effect may commit.
struct QueueAdmission {
  enum Check { HeadValid, LocalSpace, SpaceOrPop };
  Check check;
  /// Access IDs. Only earlier, reached pops of this transaction count.
  /// Other transactions must already have their FINAL fire and pop.
  std::vector<unsigned> priorPops, externalPops;
  bool rawPop = false;
};

struct QueueAccess {
  unsigned queue;
  unsigned transaction;
  unsigned step; // BoundTransaction::effects, including the Method call chain.
  StructuredFifoAccess kind;
  analysis::Conditions::Id condition; // Necessary explicit terms, never credit.
  bool mayRepeat;
  QueueAdmission admission;
};

struct QueueDependency {
  unsigned from, to; // BoundTransaction IDs.
  struct Reason {
    enum Kind { PopCredit, ReadySignal, RuleResult };
    Kind kind;
    std::optional<unsigned> pop, push; // Access IDs when applicable.
  };
  std::vector<Reason> reasons;
};

struct QueueAnalysis {
  std::vector<BoundQueue> queues;
  llvm::DenseMap<TransactionAnalysis::IndexKey, unsigned> queueIds;
  std::vector<QueueAccess> accesses;
  uint64_t comparisons = 0;
  void print(const StructuredProgram &program, llvm::ArrayRef<QueueDependency> edges,
             llvm::raw_ostream &out) const;
};

} // namespace acir::gfir
#endif
