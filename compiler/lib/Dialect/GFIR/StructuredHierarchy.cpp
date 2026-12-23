#include "pycircuit/Dialect/GFIR/StructuredProgram.h"

#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/SmallVector.h"
#include "mlir/IR/SymbolTable.h"

using namespace mlir;

namespace acir::gfir {

namespace {

// One entry per actual instance. A bound keeps a shallow definition from
// turning a small package into an unbounded walk.
constexpr size_t maxOccurrences = 1u << 16;

} // namespace

std::string StructuredHierarchy::describe(StringRef root,
                                          unsigned occurrence) const {
  SmallVector<StringRef, 4> segments;
  for (std::optional<unsigned> at = occurrence; at; at = occurrences[*at].parent)
    if (occurrences[*at].parent) {
      InstanceOp declaration = occurrences[*at].declaration;
      segments.push_back(declaration.getSymName());
    }
  std::string path = root.str();
  for (StringRef segment : llvm::reverse(segments))
    (path += '.') += segment;
  return path;
}

FailureOr<StructuredHierarchy>
bindStructuredHierarchy(mlir::ModuleOp package, const StructuredProgram &program) {
  const auto &definitions = program.definitions;
  StructuredHierarchy hierarchy;
  llvm::DenseMap<Operation *, unsigned> byModule;
  for (auto [index, definition] : llvm::enumerate(definitions)) {
    ModuleOp module = definition.module;
    byModule.try_emplace(module.getOperation(), index);
  }
  hierarchy.occurrences.push_back({program.rootIndex, InstanceOp(), std::nullopt, {}, {}});
  // Children are appended while the walk proceeds: breadth-first order.
  for (unsigned index = 0; index < hierarchy.occurrences.size(); ++index) {
    ModuleOp owner = definitions[hierarchy.occurrences[index].definition].module;
    auto &body = owner.getBody().front();
    llvm::DenseMap<Operation *, unsigned> owned;
    for (InstanceOp instance : body.getOps<InstanceOp>()) {
      auto found = byModule.find(SymbolTable::lookupSymbolIn(
          package, instance.getCalleeAttr().getValue()));
      if (found == byModule.end())
        continue; // A native resource stays declared in its owner.
      if (hierarchy.occurrences.size() >= maxOccurrences)
        return instance.emitOpError("instance tree exceeds ")
               << maxOccurrences << " actual instances";
      unsigned child = hierarchy.occurrences.size();
      hierarchy.occurrences.push_back({found->second, instance, index, {}, {}});
      hierarchy.occurrences[index].children.push_back(child);
      owned.try_emplace(instance.getOperation(), child);
    }
    // Every owned instance exists before any reference is resolved, so an
    // actual may name a sibling declared later in the same module.
    for (InstanceOp instance : body.getOps<InstanceOp>()) {
      auto actuals = program.referenceActuals.find(instance);
      if (actuals == program.referenceActuals.end())
        continue;
      unsigned child = owned.lookup(instance.getOperation());
      for (auto [position, actual] : llvm::enumerate(actuals->second)) {
        unsigned target;
        if (actual.local) {
          auto local = owned.find(actual.local);
          if (local == owned.end())
            return instance.emitOpError("a reference actual must name an owned "
                                        "ordinary instance of the enclosing module");
          if (local->second == child)
            return instance.emitOpError("an instance cannot be its own module reference");
          target = local->second;
        } else {
          const auto &references = hierarchy.occurrences[index].references;
          if (*actual.formal >= references.size())
            return instance.emitOpError("a forwarded reference must name a "
                                        "reference formal of the enclosing module");
          target = references[*actual.formal];
        }
        auto &targetOccurrence = hierarchy.occurrences[target];
        ModuleOp targetModule = definitions[targetOccurrence.definition].module;
        if (targetModule.getOperation() !=
            SymbolTable::lookupSymbolIn(package, actual.target.getValue()))
          return instance.emitOpError("reference actual and callee formal ")
                 << position << " accept different definitions";
        hierarchy.occurrences[child].references.push_back(target);
      }
    }
    // Every bound child Method call of this definition lands on an actual
    // instance of the Method's definition.
    const auto &plan = definitions[hierarchy.occurrences[index].definition].clocked;
    if (!plan)
      continue;
    for (Operation &callable : body) {
      if (!isa<RuleOp, MethodOp>(callable))
        continue;
      auto checked = callable.walk([&](CallOp call) -> WalkResult {
        auto bound = plan->childMethodCalls.find(call);
        if (bound == plan->childMethodCalls.end())
          return WalkResult::advance();
        const auto &binding = bound->second;
        // A writable-formal binding on the calling definition itself.
        if (binding.path.empty() && !binding.formal)
          return WalkResult::advance();
        unsigned receiver = index;
        if (binding.formal) {
          auto references = hierarchy.occurrences[index].references;
          if (*binding.formal >= references.size()) {
            call.emitOpError("module reference call names a formal that has no actual");
            return WalkResult::interrupt();
          }
          receiver = references[*binding.formal];
        }
        for (InstanceOp step : binding.path) {
          unsigned next = 0;
          bool found = false;
          for (unsigned candidate : hierarchy.occurrences[receiver].children)
            if (hierarchy.occurrences[candidate].declaration == step) {
              next = candidate;
              found = true;
              break;
            }
          if (!found) {
            call.emitOpError("call receiver path must stay inside declared instances");
            return WalkResult::interrupt();
          }
          receiver = next;
        }
        if (hierarchy.occurrences[receiver].definition != binding.definition) {
          call.emitOpError("call receiver must be an instance of the Method's definition");
          return WalkResult::interrupt();
        }
        hierarchy.receivers.try_emplace({index, call}, receiver);
        return WalkResult::advance();
      });
      if (checked.wasInterrupted())
        return failure();
    }
  }
  // A reference is not an ownership edge and is never walked to find
  // instances. A cycle of references still has no instance to start from, so
  // it is refused by its path. 1 marks an occurrence on the current path.
  SmallVector<unsigned char, 0> mark(hierarchy.occurrences.size(), 0);
  struct Frame { unsigned occurrence; unsigned next; };
  SmallVector<Frame, 64> path;
  for (unsigned start = 0; start < hierarchy.occurrences.size(); ++start) {
    if (mark[start])
      continue;
    mark[start] = 1;
    path.push_back({start, 0});
    while (!path.empty()) {
      const auto &references = hierarchy.occurrences[path.back().occurrence].references;
      if (path.back().next == references.size()) {
        mark[path.back().occurrence] = 2;
        path.pop_back();
        continue;
      }
      unsigned to = references[path.back().next++];
      if (mark[to] == 2)
        continue;
      if (mark[to] == 1) {
        std::string names;
        for (const Frame &frame : path)
          if (!names.empty() || frame.occurrence == to)
            names += hierarchy.describe("root", frame.occurrence) + " -> ";
        names += hierarchy.describe("root", to);
        return hierarchy.occurrences[path.back().occurrence].declaration.emitOpError(
            "reference bindings form a cycle: " + names);
      }
      mark[to] = 1;
      path.push_back({to, 0});
    }
  }
  return hierarchy;
}

} // namespace acir::gfir
