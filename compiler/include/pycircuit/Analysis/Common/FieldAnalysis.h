// SPDX-License-Identifier: BSD-3-Clause
#pragma once

#include "pycircuit/Analysis/Common/TypeResolution.h"
#include "llvm/ADT/ArrayRef.h"
#include "llvm/ADT/SmallVector.h"
#include <cstdint>
#include <functional>
#include <memory>

namespace acir::analysis {

using FieldID = uint64_t;
using FieldDebit = std::function<mlir::LogicalResult(uint64_t, mlir::Operation *)>;

struct FieldDecl {
  mlir::StringAttr name;
  mlir::Type declaredType;
  unsigned ordinal;
};

/// Direct declarations only. The linker can use this index without binding
/// any parameters or constructing a tree for a partially built package.
class FieldIndex {
public:
  /// A successful null result means no such field. The operation supplies
  /// the diagnostic appropriate to its projection semantics.
  mlir::FailureOr<const FieldDecl *>
  lookup(mlir::Operation *decl, mlir::StringAttr name, mlir::Operation *site,
         const FieldDebit &debit = {});

private:
  friend class FieldAnalysis;
  friend class FieldTree;
  struct Record {
    llvm::SmallVector<FieldDecl, 0> fields;
    llvm::DenseMap<mlir::StringAttr, unsigned> ordinals;
    const FieldDecl *find(mlir::StringAttr name) const;
  };
  mlir::FailureOr<const Record *> get(mlir::Operation *decl,
                                      mlir::Operation *site,
                                      const FieldDebit &debit);
  llvm::DenseMap<mlir::Operation *, std::unique_ptr<Record>> records;
};

class FieldTree;

struct FieldInfo {
  FieldID startID; // Relative to the enclosing record.
  mlir::Type type;
  const FieldTree *child;
};

/// A position in one root. The same child can occur at many positions.
/// Value, instance, row and guard identities belong to the caller.
struct FieldRef {
  const FieldTree *root;
  const FieldTree *child;
  FieldID id;
  uint64_t size;
  mlir::Type type;
  unsigned ordinal; // Direct index in the parent, unused for the root.

  bool contains(FieldID other) const { return other >= id && other - id < size; }
  bool contains(const FieldRef &other) const {
    return root == other.root && contains(other.id) &&
           other.size <= size - (other.id - id);
  }
  bool overlaps(const FieldRef &other) const {
    return root == other.root && (contains(other.id) || other.contains(id));
  }
};

struct LogicalLeaves {
  // Paths and IDs are aligned in declaration order. IDs strictly increase.
  llvm::SmallVector<ac::FieldPath> paths;
  llvm::SmallVector<FieldID> ids;
};

/// Preorder numbering starts at zero. Tables preserve the selected type but
/// delegate all logical descendants to a single element tree.
class FieldTree {
public:
  mlir::Type type;
  uint64_t nodeCount = 1;
  uint64_t leafCount = 1; // Cardinality queries do not need expanded paths.

  llvm::ArrayRef<FieldInfo> getFields() const { return structure().fields; }
  const FieldInfo *find(mlir::StringAttr name) const;
  mlir::FailureOr<FieldRef> lookup(llvm::ArrayRef<mlir::StringAttr> path,
                                   mlir::Operation *site,
                                   const FieldDebit &debit = {}) const;
  mlir::FailureOr<FieldRef> getField(FieldID id, mlir::Operation *site,
                                    const FieldDebit &debit = {}) const;
  mlir::FailureOr<ac::FieldPath> getPath(FieldID id, mlir::Operation *site,
                                         const FieldDebit &debit = {}) const;
  mlir::FailureOr<const LogicalLeaves *>
  getLeaves(mlir::Operation *site, const FieldDebit &debit = {}) const;
  bool hasCachedLeaves() const { return bool(structure().leaves); }

private:
  friend class FieldAnalysis;
  const FieldTree &structure() const { return element ? *element : *this; }
  mlir::FailureOr<FieldRef> locate(FieldID id, ac::FieldPath *path,
                                   mlir::Operation *site,
                                   const FieldDebit &debit) const;
  const FieldIndex::Record *record = nullptr;
  const FieldTree *element = nullptr;
  llvm::SmallVector<FieldInfo, 0> fields;
  mutable std::unique_ptr<LogicalLeaves> leaves;
};

/// Owned by one stable package analysis. Never retain a caller's budget or
/// diagnostic site. Records and trees have stable addresses across rehashes.
class FieldAnalysis {
public:
  FieldIndex declarations;
  using Resolve = llvm::function_ref<mlir::FailureOr<ResolvedType>(mlir::Type)>;
  mlir::FailureOr<const FieldTree *>
  get(mlir::Type input, const BindingKey &scope, mlir::Operation *site,
      Resolve resolve, const FieldDebit &debit);

private:
  llvm::DenseMap<std::pair<mlir::Type, BindingKey>, std::unique_ptr<FieldTree>>
      trees;
};

} // namespace acir::analysis
