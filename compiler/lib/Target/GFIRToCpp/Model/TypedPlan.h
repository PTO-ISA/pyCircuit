#ifndef PYCIRCUIT_GFIRTOCPP_TYPEDPLAN_H
#define PYCIRCUIT_GFIRTOCPP_TYPEDPLAN_H

#include "Target/GFIRToCpp/Model/CppModel.h"
#include "Target/GFIRToCpp/Model/SchedulePlan.h"
#include "Target/GFIRToCpp/Model/StaticLoopPlan.h"
#include "pycircuit/Dialect/GFIR/StructuredProgram.h"
#include "mlir/IR/BuiltinOps.h"
#include "llvm/ADT/DenseSet.h"

namespace acir::gfir_to_cpp {

using TypeId = unsigned;
struct ValueType {
  mlir::Type type;
  std::string cpp;
  std::vector<std::pair<std::string, TypeId>> fields;
};

// Keep access paths relative to a shared module definition. Its parent binds
// the borrowed members on each actual instance before the first Work.
struct ModuleBindings {
  StaticLayout layout;
  // Resolve Struct projections and creations once, without broadening
  // the field-level dependencies of any consumer.
  std::vector<unsigned> fieldSources;
  struct Reference {
    std::string member;
    unsigned definition;
  };
  struct Method {
    std::string callee;
    llvm::SmallVector<mlir::Value, 2> arguments;
  };
  std::vector<Reference> references;
  std::vector<std::pair<std::string, std::string>> links;
  llvm::DenseMap<mlir::Operation *, unsigned> graphCalls;
  llvm::DenseMap<mlir::Operation *, Method> methods;
};

// Types are interned bottom-up, including nested fields. Each module's C++
// definition is shared by all occurrences. Only slot bounds depend on actual
// writers, so they use the maximum over occurrences of a declaration.
struct TypedPlan {
  TypedPlan(const gfir::StructuredProgram &program,
            const analysis::DeclarationIndex &declarations)
      : program(program), declarations(declarations) {}
  const gfir::StructuredProgram &program;
  const analysis::DeclarationIndex &declarations;
  SchedulePlan schedule;
  // Fully live, unguarded Struct inputs and Queue payloads with typed storage.
  llvm::DenseSet<mlir::Value> wholeStructs;
  std::vector<ModuleBindings> bindings; // GFIR definition index.
  llvm::DenseMap<mlir::Operation *, unsigned> writers;
  struct MemorySlots { unsigned requesters = 0, writers = 0; };
  llvm::DenseMap<mlir::Operation *, MemorySlots> memorySlots;
  struct Credit { bool earlier = false, external = false; };
  llvm::DenseMap<mlir::Operation *, Credit> pushCredit;
  llvm::DenseMap<mlir::Type, TypeId> ids;
  // Borrow shape-only results for table.index from the package analysis.
  llvm::DenseMap<mlir::ArrayAttr, const analysis::TableShape *> indexShapes;
  std::vector<ValueType> types;
  unsigned popCapacity = 0;
  const std::string &type(mlir::Type t) const { return types.at(ids.at(t)).cpp; }
};

std::string identifier(llvm::StringRef name);
// Resolve an ordered read/write using the same declaration as GFIR analysis.
gfir::VarOp stateForAccess(const gfir::StructuredDefinition &definition,
                           mlir::Operation *access);
bool isTypeOrResource(mlir::Operation *operation);
mlir::LogicalResult planAggregateTransfers(CppModel &model,
                                          const ac::HardwareAnalysis &hardware);
mlir::LogicalResult planTypedModel(CppModel &model,
                                   const ac::HardwareAnalysis &hardware);
// Runs after planTypedModel, once model.parallelWaves is known.
mlir::LogicalResult planWorkSchedule(CppModel &model,
                                     const ac::HardwareAnalysis &hardware);
std::string typedSupport(const TypedPlan &plan);
struct ModuleFiles { std::string header, source; };
mlir::FailureOr<ModuleFiles> emitScheduled(const CppModel &model, unsigned index);

} // namespace acir::gfir_to_cpp
#endif
