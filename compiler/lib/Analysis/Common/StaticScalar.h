// SPDX-License-Identifier: BSD-3-Clause
#pragma once

#include "Dialect/ACIR/SourceValueSemantics.h"

namespace acir::analysis {

/// Attribute and SSA evaluators must make the same demand decision before
/// touching a potentially failing operand. The caller handles symbolic values.
inline bool shortCircuits(ac::detail::ValueEvaluation kind, bool lhs) {
  using ac::detail::ValueEvaluation;
  return lhs ? kind == ValueEvaluation::OrShortCircuit
             : kind == ValueEvaluation::AndShortCircuit;
}

} // namespace acir::analysis
