// SPDX-License-Identifier: BSD-3-Clause
#pragma once

#include "pycircuit/Analysis/Common/TypeResolution.h"
#include "llvm/ADT/ArrayRef.h"
#include "llvm/ADT/SmallVector.h"
#include <cstdint>
#include <memory>
#include <optional>

namespace acir::analysis {

/// Checked, positive extents in row-major order. Shape-only consumers need
/// no information about the element's physical representation.
struct TableShape {
  llvm::SmallVector<uint64_t> dimensions;
  uint64_t elementCount = 1;

  /// Requires a valid ordinal (< elementCount).
  llvm::SmallVector<uint64_t> coordinates(uint64_t ordinal) const;
  std::optional<uint64_t> ordinal(llvm::ArrayRef<uint64_t> coords) const;
};

struct PackedLayout;

struct FieldLayout {
  mlir::StringAttr name;
  mlir::Type declaredType; // Preserve the type spelling used in IR projections.
  uint64_t low;
  const PackedLayout *layout;
};

struct TableLayout {
  const TableShape *shape = nullptr;
  const PackedLayout *element = nullptr;

  /// Ordinal zero occupies the most significant element.
  std::optional<uint64_t> elementLow(uint64_t ordinal) const;
  std::optional<uint64_t> elementOrdinal(uint64_t bit) const;
};

/// One concrete type in one binding context. Struct fields are in declaration
/// order with offsets relative to this layout. Tables have one element layout
/// regardless of their size. Only a request for leaves expands paths.
struct PackedLayout {
  mlir::Type type;
  uint64_t width = 0;
  llvm::SmallVector<FieldLayout, 0> fields;
  TableLayout table;

  llvm::ArrayRef<ac::PackedLeaf> getLeaves() const;
  bool hasCachedLeaves() const { return bool(leaves); }

private:
  mutable std::unique_ptr<llvm::SmallVector<ac::PackedLeaf>> leaves;
};

/// Per-package query cache, owned alongside C1. Borrowed results remain
/// stable until the analysis is destroyed, including across map growth.
class PackedLayoutAnalysis {
public:
  using Evaluate =
      llvm::function_ref<mlir::FailureOr<mlir::Attribute>(ac::StaticExprAttr)>;
  using Resolve = llvm::function_ref<mlir::FailureOr<ResolvedType>(mlir::Type)>;

  mlir::FailureOr<const PackedLayout *>
  get(mlir::Type type, const BindingKey &scope, mlir::Operation *site,
      Resolve resolve, Evaluate evaluate);
  mlir::FailureOr<const TableShape *>
  getShape(mlir::ArrayAttr shape, const BindingKey &scope, mlir::Operation *site,
           Evaluate evaluate);

private:
  // A null pointer marks an active query. Failures remove the entry.
  llvm::DenseMap<std::pair<mlir::Type, BindingKey>, std::unique_ptr<PackedLayout>>
      layouts;
  llvm::DenseMap<std::pair<mlir::ArrayAttr, BindingKey>,
                 std::unique_ptr<TableShape>> shapes;
};

} // namespace acir::analysis
