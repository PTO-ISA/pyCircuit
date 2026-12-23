// SPDX-License-Identifier: BSD-3-Clause
#pragma once

#include "pycircuit/Analysis/Common/DeclarationIndex.h"
#include "pycircuit/Analysis/Common/FieldAnalysis.h"
#include "pycircuit/Analysis/Common/PackedLayout.h"
#include "pycircuit/Analysis/Common/StaticExpression.h"
#include "mlir/IR/Location.h"
#include "mlir/IR/Value.h"
#include "llvm/ADT/MapVector.h"

namespace acir::analysis {

/// Package queries are independent of the current loop index. Keep these
/// caches for the lifetime of one immutable set of type declarations.
class ConstructionQueries {
public:
  explicit ConstructionQueries(mlir::Block &package);
  mlir::FailureOr<StaticResult>
  resolveStatic(ac::StaticExprAttr expr, const ac::HardwareBindings &bindings,
                mlir::Operation *site);
  mlir::FailureOr<ResolvedType>
  resolveType(mlir::Type type, const ac::HardwareBindings &bindings,
              mlir::Operation *site);
  mlir::FailureOr<const PackedLayout *>
  layout(mlir::Type type, const ac::HardwareBindings &bindings,
         mlir::Operation *site);
  mlir::FailureOr<const FieldTree *>
  fields(mlir::Type type, const ac::HardwareBindings &bindings,
         mlir::Operation *site);

private:
  struct Scope;
  DeclarationIndex declarations;
  TypeResolution types;
  StaticExpressionAnalysis statics;
  PackedLayoutAnalysis layouts;
  FieldAnalysis fieldTrees;
};

/// One logical invocation of a construction graph. Adapters own the dialect
/// grammar and static eligibility checks. Only demanded scalar expressions
/// are evaluated. Hardware data never enters the scalar environment.
class ConstructionContext {
public:
  using Demand = llvm::function_ref<mlir::FailureOr<mlir::Attribute>()>;
  using Body = llvm::function_ref<mlir::LogicalResult(
      uint64_t, llvm::ArrayRef<mlir::Attribute>,
      llvm::SmallVectorImpl<mlir::Attribute> &)>;

  explicit ConstructionContext(
      uint64_t budget = ac::HardwareSourceCheckLimits{}.maxWorkUnits)
      : frames(1), remaining(budget) {}

  static ac::MathIntAttr literal(mlir::MLIRContext *context, uint64_t value);
  static mlir::FailureOr<uint64_t> integer(mlir::Location loc,
                                           mlir::Attribute value);
  static mlir::FailureOr<mlir::Attribute>
  unary(mlir::Location loc, llvm::StringRef opcode, mlir::Attribute operand);
  static mlir::FailureOr<mlir::Attribute>
  binary(mlir::Location loc, llvm::StringRef opcode, mlir::Attribute lhs,
         mlir::Attribute rhs);
  static mlir::FailureOr<mlir::Attribute>
  binary(mlir::Location loc, llvm::StringRef opcode, mlir::Attribute lhs,
         Demand rhs);

  mlir::LogicalResult bind(mlir::Value value, mlir::Attribute scalar);
  mlir::Attribute lookup(mlir::Value value) const;
  mlir::FailureOr<mlir::Attribute> evaluate(mlir::Value value, Demand compute);

  /// Carry is replaced simultaneously after a successful yield. The caller
  /// observes only the final tuple and keeps its input tuple on failure.
  mlir::LogicalResult forRange(mlir::Location loc, uint64_t count,
                               llvm::SmallVectorImpl<mlir::Attribute> &carry,
                               Body body);
  mlir::LogicalResult
  forRange(mlir::Location loc, uint64_t count,
           llvm::function_ref<mlir::LogicalResult(uint64_t)> body);
  mlir::LogicalResult
  branch(mlir::Location loc, mlir::Attribute condition,
         llvm::function_ref<mlir::LogicalResult(bool)> body);
  llvm::ArrayRef<uint64_t> coordinates() const { return indices; }
  mlir::LogicalResult charge(mlir::Location loc, uint64_t units = 1);

private:
  using Frame = llvm::DenseMap<mlir::Value, mlir::Attribute>;
  llvm::SmallVector<Frame, 2> frames;
  llvm::SmallVector<uint64_t, 2> indices;
  uint64_t remaining;
  unsigned evaluating = 0;
};

/// A sparse connection array. A forward reference is legal until finish().
/// The owner supplies the identity of each logical driver (including its
/// iteration coordinate) and the canonical hardware type for both ends.
class ConstructionArray {
public:
  ConstructionArray(mlir::Type type, uint64_t count)
      : type(type), count(count) {}
  mlir::LogicalResult read(mlir::Location loc, uint64_t index);
  mlir::LogicalResult bind(mlir::Location loc, uint64_t index,
                           mlir::Type driverType, uint64_t driver);
  mlir::LogicalResult finish() const;
  std::optional<uint64_t> lookup(uint64_t index) const;

private:
  struct Slot {
    std::optional<mlir::Location> firstRead;
    std::optional<uint64_t> driver;
  };
  mlir::Type type;
  uint64_t count;
  llvm::MapVector<uint64_t, Slot> slots;
};

} // namespace acir::analysis
