#ifndef PYCIRCUIT_ANALYSIS_GFIR_TRANSACTIONS_H
#define PYCIRCUIT_ANALYSIS_GFIR_TRANSACTIONS_H

#include "pycircuit/Analysis/Common/Condition.h"
#include "mlir/IR/BuiltinAttributes.h"
#include "mlir/IR/Value.h"
#include "llvm/ADT/ArrayRef.h"
#include "llvm/ADT/DenseMap.h"
#include "llvm/Support/raw_ostream.h"
#include <memory>
#include <vector>

namespace acir::gfir {
struct StructuredProgram;

struct StateKey {
  unsigned ownerOccurrence;
  mlir::Operation *variable;
  bool operator==(const StateKey &) const = default;
};

struct ResourceKey {
  unsigned ownerOccurrence;
  mlir::Operation *declaration;
};

/// A summary is shared by all occurrences and callers. The operations
/// retain their own regions, operands, results, source sites and types.
struct CallableSummary {
  mlir::Operation *callable;
  std::vector<mlir::Operation *> ordered;
};

/// State reaching an access in one outer transaction. A join may have a
/// preceding write on some paths without any single defining write.
struct ReachingWrite {
  enum Kind { Initial, Single, Merged };
  Kind kind = Initial;
  unsigned step = 0; // Valid only for Single.
};

struct BoundEffect {
  enum Kind { Call, Read, Write, Guard, Queue, Memory, Observe, Return, Branch, Loop };
  Kind kind;
  mlir::Operation *site;
  unsigned ownerOccurrence;
  unsigned frame;
  analysis::Conditions::Id path;
  mlir::Operation *target = nullptr;
  ReachingWrite previousWrite;
  std::optional<unsigned> caller;
  std::optional<analysis::Literal> predicate;
  bool mayRepeat = false; // Includes loops enclosing any caller.
  /// Dense outer Rule lane -> actual owner's lane. Empty means identity.
  llvm::ArrayRef<unsigned> lanes = {};
  unsigned lane(unsigned origin) const { return lanes.empty() ? origin : lanes[origin]; }
};

struct BoundTransaction {
  unsigned originOccurrence;
  mlir::Operation *rule;
  std::vector<StateKey> writes;
  std::vector<BoundEffect> effects;
  /// Necessary guard terms common to every successful path.
  analysis::Conditions::Id required = analysis::Conditions::always;
};

/// Verified path within one actual StateKey. An absent path denotes the
/// whole object at that level. An indexed write with no fixed row may
/// reach any row. The original dynamic index stays on the WriteOp.
struct WriteRegion {
  mlir::ArrayAttr fields;
  bool indexed;
  std::optional<uint64_t> row;
  mlir::ArrayAttr rowFields;

  bool disjoint(const WriteRegion &other) const;
};

struct WriteSite {
  unsigned transaction;
  unsigned effect;
  analysis::Conditions::Id condition;
  WriteRegion region;
};

struct StateAccesses {
  /// Appended in transaction order, with repeated writes kept together.
  std::vector<WriteSite> writes;
  /// Maximum distinct (Rule, lane) candidates on one physical instance.
  unsigned writerCapacity = 0;
};

/// Resource accesses share the enclosing Rule's explicit guard and branch
/// conditions. Availability or a later choice of winner cannot prove exclusion.
struct BoundResourceAccess {
  unsigned transaction, step;
  analysis::Conditions::Id condition;
};

struct TransactionAnalysis {
  std::vector<CallableSummary> summaries;
  std::vector<BoundTransaction> transactions;
  std::vector<ResourceKey> resources;
  std::vector<BoundResourceAccess> resourceAccesses;
  using IndexKey = std::pair<unsigned, mlir::Operation *>;
  llvm::DenseMap<IndexKey, StateAccesses> states;
  analysis::Conditions conditions;
  llvm::DenseMap<unsigned, std::pair<unsigned, mlir::Value>> sources;
  // Direct maps borrow immutable definition plans. Keep composed maps
  // alive across copies of the program too, as effects hold ArrayRefs.
  std::vector<std::shared_ptr<const std::vector<unsigned>>> composedLanes;
  struct ProjectedAtom {
    unsigned source;
    llvm::ArrayRef<unsigned> lanes; // Empty here denotes a scalar broadcast.
  };
  llvm::DenseMap<unsigned, ProjectedAtom> projections;
  uint64_t bindings = 0;
  uint64_t accesses = 0;
  uint64_t comparisons = 0;
  void print(const StructuredProgram &program, llvm::raw_ostream &out) const;
};

} // namespace acir::gfir
#endif
