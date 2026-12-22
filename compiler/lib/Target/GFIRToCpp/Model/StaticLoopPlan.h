// SPDX-License-Identifier: BSD-3-Clause
#ifndef PYCIRCUIT_GFIRTOCPP_STATICLOOPPLAN_H
#define PYCIRCUIT_GFIRTOCPP_STATICLOOPPLAN_H

#include "llvm/ADT/ArrayRef.h"
#include "llvm/ADT/DenseMap.h"
#include "mlir/IR/BuiltinAttributes.h"
#include <compare>
#include <optional>
#include <string>
#include <vector>

namespace mlir { class Operation; }
namespace acir::gfir { struct StructuredDefinition; }
namespace acir::gfir_to_cpp {
struct CppModel;

// Indices are local to one definition. A lane is an actual declaration,
// never the ordinal taken on trust from a source expansion.
struct Lane {
  unsigned bank, index;
};
struct InstanceBank {
  std::string name;
  std::vector<unsigned> members;
};
struct BankLayout {
  std::vector<InstanceBank> banks;
  std::vector<std::optional<Lane>> lanes;
  std::string access(Lane lane) const;
};
struct StaticLayout {
  BankLayout children, queues;
  llvm::DenseMap<mlir::Operation *, unsigned> queueIndex;
};

using LoopSources = llvm::DenseMap<mlir::Operation *, mlir::ArrayAttr>;
LoopSources indexLoopSources(const CppModel &model);
void planStaticStorage(CppModel &model, unsigned index,
                       const gfir::StructuredDefinition &def, mlir::ArrayAttr rows);

// Each accepted operation encodes its complete operand selection. Direct
// sources retain their exact field id. Child sources use the SAME lane on
// another bank and the verified field number. Anything else is a barrier.
struct LaneOp {
  enum Kind { Visit, Work, Input, Transfer };
  Kind kind;
  unsigned bank;
  unsigned port = 0, source = 0, output = 0;
  unsigned aggregateDepth = 0;
  auto operator<=>(const LaneOp &) const = default;
};
struct LaneEvent {
  LaneOp op;
  unsigned lane;
};
struct LoopRun {
  unsigned first; // index into original sequence, also for scalar fallback
  unsigned lane, count;
  bool reverse;
  std::vector<LaneOp> body; // empty for a scalar barrier
  std::optional<unsigned> helper;
};
std::vector<LoopRun> groupScheduledLanes(
    llvm::ArrayRef<std::optional<LaneEvent>> events, bool shareBodies);

} // namespace acir::gfir_to_cpp
#endif
