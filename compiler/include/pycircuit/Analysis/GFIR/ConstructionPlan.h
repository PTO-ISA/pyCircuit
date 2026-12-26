// SPDX-License-Identifier: BSD-3-Clause
#pragma once

#include "pycircuit/Dialect/GFIR/GFIROps.h"
#include "llvm/ADT/DenseMap.h"
#include <optional>
#include <vector>

namespace acir::gfir {

/// One hardware template with a row-major construction domain. Dense lane
/// k denotes active[k], not necessarily coordinate k or execution step k.
struct ConstructionDomain {
  std::vector<unsigned> extents;
  std::vector<unsigned> active;
  bool operator==(const ConstructionDomain &) const = default;
};

/// Local to one bound module definition. The parent occurrence distinguishes
/// multiple uses of this same definition. Scalar broadcasts have no entry.
struct ConstructionPlan {
  llvm::DenseMap<mlir::Operation *, ConstructionDomain> domains;

  // Declaration order and source binding are resolved while evaluating
  // the construction, before any scheduling or target naming decisions.
  struct InstanceBinding {
    mlir::Operation *declaration;
    unsigned lane;
    mlir::StringAttr source;
    std::optional<uint64_t> element;
  };
  // One sequence per outer loop. Multi-result calls own one occurrence.
  std::vector<std::vector<InstanceBinding>> instanceGroups;

  const ConstructionDomain *domain(mlir::Operation *op) const {
    auto it = domains.find(op);
    return it == domains.end() ? nullptr : &it->second;
  }

  unsigned lanes(mlir::Operation *op) const {
    auto *d = domain(op);
    return d ? d->active.size() : 1;
  }
};

/// Bind all declarations before checking indexed connections. The returned
/// plan borrows the verified IR and is invalidated by changes to the module.
mlir::FailureOr<ConstructionPlan> bindConstruction(ModuleOp module);

} // namespace acir::gfir
