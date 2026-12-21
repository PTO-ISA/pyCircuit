// SPDX-License-Identifier: BSD-3-Clause
#include "pycircuit/Transforms/GFIR/ReuseReads.h"

#include "Analysis/GFIR/ReadAnalysis.h"
#include "Dialect/GFIR/StructuredVerification.h"
#include "pycircuit/Analysis/GFIR/ProgramAnalysis.h"
#include "mlir/IR/OperationSupport.h"
#include "mlir/Interfaces/SideEffectInterfaces.h"
#include "mlir/Pass/Pass.h"
#include "mlir/Pass/PassRegistry.h"
#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/StringMap.h"
#include "llvm/ADT/StringSet.h"
#include <algorithm>
#include <unordered_map>

using namespace mlir;

namespace acir::gfir {
namespace {

// Only leaf operations enter the table. Include receiver, interface,
// attributes, exact SSA inputs and all result types, ignoring source location.
struct ReadKey {
  size_t operator()(Operation *op) const {
    using Eq = OperationEquivalence;
    return Eq::computeHash(op, Eq::directHashValue, Eq::ignoreHashValue,
                           Eq::IgnoreLocations);
  }
  bool operator()(Operation *lhs, Operation *rhs) const {
    return lhs->getOperands() == rhs->getOperands() &&
           OperationEquivalence::isEquivalentTo(
               lhs, rhs, OperationEquivalence::IgnoreLocations);
  }
};

class ReadCache {
  struct Entry {
    Operation *producer;
    unsigned version;
  };
  std::unordered_map<Operation *, Entry, ReadKey, ReadKey> reads;
  llvm::DenseMap<Operation *, unsigned> versions;
  unsigned sequence = 0;

public:
  // Key invalidation by declaration, not by the spelling of the receiver.
  // An alias write invalidates all instances of this declaration. This may
  // miss reuse across siblings but never shares a value between receivers.
  void write(Operation *state) { versions[state] = ++sequence; }
  void clear() { reads.clear(); }

  bool reuse(Operation *op, ArrayRef<Operation *> states = {}) {
    // The latest write serial changes whenever ANY dependency is written.
    unsigned version = 0;
    for (auto *state : states)
      version = std::max(version, versions.lookup(state));
    auto [it, fresh] = reads.try_emplace(op, Entry{op, version});
    if (fresh)
      return false;
    auto &entry = it->second;
    if (entry.version != version) {
      entry = {op, version};
      return false;
    }
    op->replaceAllUsesWith(entry.producer->getResults());
    op->erase();
    return true;
  }
};

using Locals = llvm::StringMap<Operation *>;

bool reuseOrdered(Block &block, const Locals &locals, const ReadAnalysis *analysis) {
  ReadCache cache;
  bool changed = false;
  for (Operation &op : llvm::make_early_inc_range(block)) {
    if (auto read = dyn_cast<ReadOp>(op)) {
      if (auto *state = locals.lookup(read.getStateAttr().getValue()))
        changed |= cache.reuse(&op, {state});
    } else if (auto write = dyn_cast<WriteOp>(op)) {
      if (auto *state = locals.lookup(write.getStateAttr().getValue()))
        cache.write(state);
      else
        cache.clear(); // Writable formal.
    } else if (auto call = dyn_cast<CallOp>(op)) {
      auto *access = analysis ? analysis->lookup(call) : nullptr;
      if (!access) {
        cache.clear();
        continue;
      }
      if (access->writes.empty() && op.getNumResults())
        changed |= cache.reuse(&op, access->reads.getArrayRef());
      else
        for (auto *state : access->writes)
          cache.write(state);
    } else if (isa<IfOp, LoopOp>(op)) {
      for (Region &region : op.getRegions())
        for (Block &nested : region)
          changed |= reuseOrdered(nested, locals, analysis);
      cache.clear();
    } else if (op.getNumRegions() ||
               (!isa<EffectOp, GuardOp>(op) && !isMemoryEffectFree(&op))) {
      cache.clear();
    }
  }
  return changed;
}

bool reuseBodies(Block &graph, const ReadAnalysis *analysis) {
  Locals locals;
  for (auto state : graph.getOps<VarOp>())
    locals.try_emplace(state.getSymName(), state);
  bool changed = false;
  for (Operation &op : graph)
    if (isa<RuleOp, MethodOp>(op))
      for (Block &block : op.getRegion(0))
        changed |= reuseOrdered(block, locals, analysis);
  return changed;
}

bool reuseGraphReads(mlir::ModuleOp package) {
  llvm::StringSet<> fifos;
  for (auto primitive : package.getOps<PrimitiveOp>())
    if (primitive.getNativeKind() == "fifo" && primitive.getVersion() == 1)
      fifos.insert(primitive.getSymName());

  bool changed = false;
  for (auto def : package.getOps<ModuleOp>()) {
    if (def.getBody().empty())
      continue;
    Block &graph = def.getBody().front();
    llvm::StringSet<> queues;
    for (auto inst : graph.getOps<InstanceOp>())
      if (fifos.contains(inst.getCalleeAttr().getValue()))
        queues.insert(inst.getSymName());

    // The module graph observes one snapshot. A handshake drives a port,
    // it does not change that snapshot. Preserve the three distinct lanes
    // (in particular the ready lane's downstream-pop dependency).
    ReadCache cache;
    for (Operation &op : llvm::make_early_inc_range(graph)) {
      if (isa<ReadOp>(op)) {
        changed |= cache.reuse(&op);
        continue;
      }
      auto call = dyn_cast<CallOp>(op);
      if (call && call.getInterfaceAttr() &&
          call.getInterfaceAttr().getValue() == "raw_status" &&
          call.getReceiverAttr() && !op.getNumOperands() &&
          op.getNumResults() == 3 &&
          queues.contains(call.getReceiverAttr().getRootReference().getValue()))
        changed |= cache.reuse(&op);
    }
  }
  return changed;
}

// The standalone pass sees the whole program once. During linking the
// inexpensive local pass already ran, so revisit only definitions with
// ordered Method calls. Resource calls alone cannot enable more reuse.
bool reuseVerifiedBodies(const StructuredProgram &program, bool localsDone) {
  ReadAnalysis analysis(program);
  bool changed = false;
  for (const auto &def : program.definitions) {
    if (localsDone && (!def.clocked || (def.clocked->methodCalls.empty() &&
                                       def.clocked->childMethodCalls.empty())))
      continue;
    auto module = def.module;
    changed |= reuseBodies(module.getBody().front(), &analysis);
  }
  return changed;
}

class ReuseReadsPass
    : public PassWrapper<ReuseReadsPass, OperationPass<mlir::ModuleOp>> {
public:
  MLIR_DEFINE_EXPLICIT_INTERNAL_INLINE_TYPE_ID(ReuseReadsPass)
  StringRef getArgument() const final { return "gfir-reuse-reads"; }
  StringRef getDescription() const final {
    return "Reuse GFIR state reads, FIFO status lanes and read-only Method calls";
  }
  void runOnOperation() final {
    auto &program = getAnalysis<ProgramAnalysis>().result;
    if (failed(program)) {
      signalPassFailure();
      return;
    }
    bool changed = reuseVerifiedBodies(*program, /*localsDone=*/false);
    changed |= reuseGraphReads(getOperation());
    if (!changed)
      markAllAnalysesPreserved();
    else if (failed(detail::verifyAfterRewrite(getOperation())))
      signalPassFailure();
  }
};

} // namespace

bool reuseUnboundReads(mlir::ModuleOp package) {
  bool changed = reuseGraphReads(package);
  for (auto definition : package.getOps<ModuleOp>())
    if (!definition.getBody().empty())
      changed |= reuseBodies(definition.getBody().front(), nullptr);
  return changed;
}

bool reuseBoundReads(const StructuredProgram &program) {
  return reuseVerifiedBodies(program, /*localsDone=*/true);
}

void registerReuseReadsPass() { PassRegistration<ReuseReadsPass>(); }

} // namespace acir::gfir
