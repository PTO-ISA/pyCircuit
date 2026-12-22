#ifndef PYCIRCUIT_ANALYSIS_COMMON_STATICEXPRESSION_H
#define PYCIRCUIT_ANALYSIS_COMMON_STATICEXPRESSION_H

#include "pycircuit/Dialect/ACIR/HardwareAnalysisContext.h"
#include "mlir/Support/LogicalResult.h"
#include "llvm/ADT/STLFunctionalExtras.h"
#include <utility>
#include <variant>

namespace acir::analysis {

/// A demanded width is either concrete or still dependent on the partially
/// substituted type. Preserve that type when forwarding to another scope.
using StaticWidth = std::variant<uint64_t, mlir::Type>;
using StaticWidthQuery =
    llvm::function_ref<mlir::FailureOr<StaticWidth>(mlir::Type)>;

/// Normalize a hardware static expression in its occurrence's bindings.
/// The original IR remains the source for diagnostics and scope checks.
/// A closed result is a MathIntAttr or BoolAttr. An open result is a
/// StaticExprAttr retaining symbol identities and no expression provenance.
/// Share the active stack with recursive layout and type queries.
mlir::FailureOr<mlir::Attribute> normalizeStaticExpr(
    ac::StaticExprAttr expr, const ac::HardwareBindings &bindings,
    mlir::Operation *site,
    llvm::SmallVectorImpl<std::pair<mlir::Attribute, mlir::Operation *>> &active,
    StaticWidthQuery width);

/// Rewrap a normalized value for positions that require StaticExprAttr,
/// including Table dimensions and operands in a partially folded tree.
ac::StaticExprAttr asStaticExpr(mlir::Attribute value);

} // namespace acir::analysis
#endif
