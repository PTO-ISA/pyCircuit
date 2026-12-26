// SPDX-License-Identifier: BSD-3-Clause
#pragma once

#include "pycircuit/Dialect/ACIR/HardwareAnalysisContext.h"
#include "mlir/IR/BuiltinAttributes.h"
#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/STLFunctionalExtras.h"
#include <optional>
#include <tuple>

namespace acir::analysis {

/// Immutable, insertion-order-independent identity shared by type and layout
/// queries. The owning analysis fixes the package and declaration snapshot.
using BindingKey = std::tuple<mlir::Operation *, mlir::DictionaryAttr,
                              mlir::DictionaryAttr>;
BindingKey snapshotBindings(mlir::MLIRContext *ctx,
                            const ac::HardwareBindings &bindings);

enum class ResolutionState { Symbolic, Resolved };

/// A nominal declaration is resolved without forcing its packed layout.
struct ResolvedType {
  mlir::Type canonicalType;
  ResolutionState state;
  mlir::Operation *declaration = nullptr;
};

/// One cache per stable package. The caller supplies the operation-level
/// checks and layout-aware expression evaluator for this particular scope.
class TypeResolution {
public:
  struct Queries {
    llvm::function_ref<mlir::FailureOr<mlir::Operation *>(mlir::Type)>
        declaration;
    llvm::function_ref<mlir::FailureOr<mlir::Attribute>(ac::StaticExprAttr)>
        normalize;
  };

  mlir::FailureOr<ResolvedType>
  get(mlir::Type input, const ac::HardwareBindings &bindings,
      mlir::Operation *site, Queries queries) {
    return getInScope(input, snapshotBindings(input.getContext(), bindings),
                      site, queries);
  }

  /// Recursive layout queries already have a snapshot of the same bindings.
  mlir::FailureOr<ResolvedType>
  getInScope(mlir::Type input, const BindingKey &scope,
             mlir::Operation *site, Queries queries);

private:
  // A missing value denotes an active query, not a cached failure.
  using Key = std::pair<mlir::Type, BindingKey>;
  llvm::DenseMap<Key, std::optional<ResolvedType>> results;
};

} // namespace acir::analysis
