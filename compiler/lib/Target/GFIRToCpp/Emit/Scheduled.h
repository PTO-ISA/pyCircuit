#ifndef PYCIRCUIT_GFIRTOCPP_SCHEDULED_H
#define PYCIRCUIT_GFIRTOCPP_SCHEDULED_H

#include "Target/GFIRToCpp/Emit/EmitValues.h"
#include "Target/GFIRToCpp/Support/CppSupport.h"
#include "pycircuit/Dialect/ACIR/ACIRDialect.h"
#include "mlir/IR/SymbolTable.h"
#include "llvm/ADT/STLExtras.h"
#include "llvm/Support/raw_ostream.h"

namespace acir::gfir_to_cpp {

inline std::string nameOf(mlir::Operation *op) {
  return identifier(mlir::SymbolTable::getSymbolName(op).getValue());
}

inline std::string memoryName(const gfir::StructuredMemory &memory) {
  return "mem_" + nameOf(memory.instance);
}

inline mlir::FunctionType signature(mlir::Operation *op) {
  return mlir::cast<mlir::FunctionType>(
      op->getAttrOfType<mlir::TypeAttr>("function_type").getValue());
}

// Shared by the split-file class writer and its region writer. No ordering
// decisions are made while spelling the functions.
struct ScheduledModule {
  const CppModel &model;
  unsigned defIndex;
  const Module &module;
  const TypedPlan &plan;
  const ModuleBindings &bindings;
  const gfir::StructuredDefinition &def;
  const std::vector<WorkSegment> &segments;
  bool root;
  ModuleFiles files;
  llvm::raw_string_ostream h, out;
  llvm::DenseMap<mlir::Value, std::string> graph;
  std::vector<std::string> fields;
  llvm::DenseMap<mlir::Value, std::string> compute;
  std::string clear, reset, commit, collect, init;
  const gfir::HistoryShift *history = nullptr;
  std::vector<std::pair<std::string, mlir::Value>> historyFields;
  llvm::DenseSet<mlir::Value> historyCone;
  mlir::LogicalResult planHistory();
  void historyRule();
  bool ringRead(mlir::Value value) const;
  std::string historyRecord() const;

  ScheduledModule(const CppModel &model, unsigned index);
  mlir::LogicalResult run();
  mlir::LogicalResult declarations();
  mlir::LogicalResult graphValues();
  mlir::LogicalResult initializers();
  std::string assemble(mlir::Type type, llvm::ArrayRef<unsigned> ids,
                       llvm::ArrayRef<unsigned> demand = {}) const;
  mlir::LogicalResult expression(mlir::OpResult result);
  void evaluate(const Evaluation &action);
  const std::string &transferValue(unsigned field, unsigned aggregateDepth) const;
  void emitInput(unsigned definition, llvm::StringRef receiver, unsigned port,
                 llvm::StringRef value, llvm::StringRef indent, unsigned aggregateDepth);
  void invoke(unsigned definition, llvm::StringRef receiver, unsigned part,
              llvm::StringRef failureName, llvm::StringRef indent);
  std::string indexedValue(ac::StaticGetOp get) const;
  std::string indexedChildField(ac::StaticGetOp get, unsigned source) const;
  void indexedCalls(llvm::function_ref<void(const WorkSegment &)> emit);
  void emitChildren();
  void emitClocks();
  std::string active(mlir::Operation *op) const;
  void emitQueues();
  mlir::LogicalResult body(mlir::Operation *callable, const Rule *rule);
  void work();
  void lifecycle();
  std::string resultType(mlir::Operation *op) const;
  std::string segment(unsigned index) const;
  std::string rawPop(const gfir::StructuredFifo &fifo) const;
  std::string rawReady(const gfir::StructuredFifo &fifo) const;
  std::string qname(const gfir::StructuredFifo &fifo) const {
    gfir::InstanceOp instance = fifo.instance;
    const auto &layout = bindings.layout;
    if (auto it = layout.indexedQueues.find(instance); it != layout.indexedQueues.end())
      return it->second.name + "[lane]";
    return nameOf(instance);
  }
  std::string queueObject(const gfir::StructuredFifo &fifo) const {
    auto name = "queue_" + qname(fifo);
    return fifo.instance->hasAttr("ac.async_endpoint") ? "(*" + name + ")" : name;
  }
  const std::string &get(mlir::Value value) const { return graph.at(value); }
};

} // namespace acir::gfir_to_cpp
#endif
