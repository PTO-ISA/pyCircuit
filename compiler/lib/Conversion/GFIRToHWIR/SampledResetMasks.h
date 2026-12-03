#ifndef PYCIRCUIT_CONVERSION_SAMPLEDRESETMASKS_H
#define PYCIRCUIT_CONVERSION_SAMPLEDRESETMASKS_H

#include "pycircuit/Dialect/ACIR/ACIROps.h"
#include "llvm/ADT/SmallVector.h"

namespace acir::detail {
llvm::SmallVector<unsigned> resetMaskOutputs(ac::RuleOp rule);
bool resetMaskCandidateOutput(ac::RuleOp rule, unsigned index);
bool hasResetMask(ac::RuleOp rule);

// Normalize the fire and proposal results of a sampled Rule whose reset
// captures have already been validated or constructed by lowering.
void addSampledResetMask(ac::RuleOp rule);
} // namespace acir::detail

#endif
