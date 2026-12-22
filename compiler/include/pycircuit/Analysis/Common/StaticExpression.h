#ifndef PYCIRCUIT_ANALYSIS_COMMON_STATICEXPRESSION_H
#define PYCIRCUIT_ANALYSIS_COMMON_STATICEXPRESSION_H

#include "pycircuit/Analysis/Common/TypeResolution.h"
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

/// A value is either a concrete MathIntAttr/BoolAttr or a normalized symbolic
/// expression. In particular, a concrete false is a successful resolution.
struct StaticResult {
  mlir::Attribute value;
  bool isResolved() const { return !mlir::isa<ac::StaticExprAttr>(value); }
};

/// One cache per stable package. The scope is the same immutable binding
/// snapshot used by the enclosing type or layout query. The callback and
/// diagnostic site are local to this call.
class StaticExpressionAnalysis {
public:
  mlir::FailureOr<StaticResult>
  resolveStatic(ac::StaticExprAttr expr, const ac::HardwareBindings &bindings,
                const BindingKey &scope, mlir::Operation *site,
                StaticWidthQuery width);

private:
  class Normalizer;
  using Key = std::pair<mlir::Attribute, BindingKey>;
  // A null value marks a demanded expression currently being evaluated.
  llvm::DenseMap<Key, mlir::Attribute> results;
};

/// Rewrap a normalized value for positions that require StaticExprAttr,
/// including Table dimensions and operands in a partially folded tree.
ac::StaticExprAttr asStaticExpr(mlir::Attribute value);

} // namespace acir::analysis
#endif
