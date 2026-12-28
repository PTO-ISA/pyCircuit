// SPDX-License-Identifier: BSD-3-Clause
#ifndef PYCIRCUIT_GFIRTOCPP_CHILDBATCHING_H
#define PYCIRCUIT_GFIRTOCPP_CHILDBATCHING_H

#include "Target/GFIRToCpp/Model/SchedulePlan.h"
#include "mlir/IR/Value.h"
#include "llvm/ADT/ArrayRef.h"
#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/STLFunctionalExtras.h"

// Wave parallelism runs one task per child. These two steps give each child
// as few calls per cycle as dependencies allow, so its work stays in one task.
namespace acir::gfir_to_cpp {
// Fewer concurrent tasks than this stay serial.
inline constexpr unsigned kMinParallelTasks = 4;

/// Reorders a legal node order so that the work of one root child stays
/// contiguous. Replicated children run last, as one batch. Returns an empty
/// order if the grouped nodes cannot be ordered.
std::vector<unsigned> batchByChild(
    const gfir::StructuredProgram &program, llvm::ArrayRef<unsigned> order,
    llvm::ArrayRef<unsigned> group, llvm::ArrayRef<unsigned> owner,
    const llvm::DenseMap<std::pair<unsigned, mlir::Value>, unsigned> &producer);

/// Folds consecutive steps inside one child into a single call, recursively.
std::vector<SchedulePlan::Step>
mergeChildSteps(const gfir::StructuredProgram &program,
                std::vector<std::pair<unsigned, WorkSegment>> steps,
                llvm::function_ref<unsigned(unsigned, WorkSegment)> intern);
} // namespace acir::gfir_to_cpp
#endif
