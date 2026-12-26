// SPDX-License-Identifier: BSD-3-Clause
#pragma once

#include "mlir/IR/BuiltinOps.h"
#include "llvm/ADT/DenseMap.h"
#include <cstdint>

namespace acir::ac {
class HardwareAnalysis;
}

namespace acir::gfir {

// A table leaf has two strings. Records use identically keyed dictionaries,
// and operations with several results have a top-level r0, r1, ... dictionary.
struct TableClassification {
  mlir::Attribute kind;
  mlir::Attribute pattern;
};

// Rank-one view: source = offset + stride * ordinal, reduced modulo wrap
// for rotations. A zero wrap means no reduction is needed.
struct TableIndexTransform {
  std::uint64_t offset = 0;
  std::uint64_t stride = 1;
  std::uint64_t wrap = 0;
};

// The history proof is owned by the state declaration, not the rotate op.
// enable and sample are in the surrounding module's SSA scope.
struct HistoryShift {
  mlir::StringAttr field;
  mlir::Value enable;
  mlir::Value sample;
  mlir::Operation *write;
};

struct TableAnalysis {
  llvm::DenseMap<mlir::Operation *, TableClassification> classifications;
  llvm::DenseMap<mlir::Operation *, HistoryShift> history;
  llvm::DenseMap<mlir::Operation *, TableIndexTransform> views;

  // Verification never mutates IR. Only linking and an explicit pass publish
  // the two attributes for downstream consumers.
  void annotate() const;
};

mlir::LogicalResult analyzeTables(mlir::ModuleOp package,
                                  const ac::HardwareAnalysis &hardware,
                                  TableAnalysis &result);
/// Only after verification has established the shape and parameter contracts.
mlir::LogicalResult buildTableIndices(const ac::HardwareAnalysis &hardware,
                                     TableAnalysis &result);
/// Validate labels when a reader only checks the structured package envelope.
mlir::LogicalResult verifyTableAnnotations(mlir::ModuleOp package);
void clearTableAnnotations(mlir::ModuleOp package);
void registerTableAnalysisPass();

} // namespace acir::gfir
