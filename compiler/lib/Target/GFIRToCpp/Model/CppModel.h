#ifndef PYCIRCUIT_TARGET_GFIRTOCPP_MODEL_CPPMODEL_H
#define PYCIRCUIT_TARGET_GFIRTOCPP_MODEL_CPPMODEL_H

#include "Target/Common/EmitResult.h"
#include "Target/GFIRToCpp/Model/PortModel.h"
#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/SmallVector.h"
#include "mlir/IR/BuiltinAttributes.h"

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace mlir {
class Operation;
} // namespace mlir

namespace acir::gfir_to_cpp {

struct TypedPlan;

// One gfir.effect log in a Rule. The Runtime publishes it as one record.
struct Observation {
  mlir::Operation *op = nullptr;
  // JSON text: where the site is registered, where its author wrote it, and
  // what it reports.
  std::string registration, site, spec;
  // The width of each logged value. A log without a payload has none.
  llvm::SmallVector<unsigned, 2> widths;
  // The first slot of the observation, relative to its instance's base.
  unsigned firstSlot = 0;
  // Keys of the Runtime's slot table. Every instance of the definition that
  // owns the observation shares them.
  std::uint64_t registrationKey = 0, siteKey = 0;
  // A log without a payload still reaches one slot per cycle.
  unsigned groupSize() const {
    return widths.empty() ? 1 : static_cast<unsigned>(widths.size());
  }
};

// One gfir.rule: a transaction over cycle-start state.
struct Rule {
  mlir::Operation *op = nullptr;
  std::string symbol, name;
  llvm::SmallVector<Observation, 0> observations;
};

// One owned instance. Borrowed references are resolved by the binding plan.
struct Instance {
  std::string symbol, member;
  // Set for array storage only. The indexed member expression is used in Work.
  std::string bankName;
  unsigned definition = 0;
  mlir::Operation *declaration = nullptr;
  // One entry per effective coordinate, independent of the Work schedule.
  std::vector<unsigned> coordinates;
  std::vector<std::string> laneNames;
  unsigned multiplicity() const { return coordinates.empty() ? 1 : coordinates.size(); }
  std::string laneSymbol(unsigned lane) const {
    if (coordinates.empty())
      return symbol;
    if (lane < laneNames.size() && !laneNames[lane].empty())
      return laneNames[lane];
    return symbol + "[" + std::to_string(coordinates[lane]) + "]";
  }
};

struct Module {
  mlir::Operation *op = nullptr;
  std::string symbol;
  acir::target::SourceOwner source;
  std::string className;
  llvm::SmallVector<std::string, 4> namespaces;
  std::string headerPath, sourcePath;
  llvm::SmallVector<Rule, 0> rules;
  llvm::SmallVector<mlir::Operation *, 0> methods;
  llvm::SmallVector<Instance, 0> instances;
  // Every bound call, input and reference names the same GFIR declaration.
  llvm::DenseMap<mlir::Operation *, unsigned> instanceIds;
  const Instance &instance(mlir::Operation *declaration) const {
    return instances[instanceIds.at(declaration)];
  }

  // Observations follow construction order, independently of the array
  // layout of children or the permutation chosen by the scheduler.
  std::vector<std::pair<unsigned, unsigned>> instanceOrder;
  template <typename Fn> void forEachOccurrence(Fn visit) const {
    if (!instanceOrder.empty()) {
      for (auto [i, lane] : instanceOrder)
        visit(i, lane);
      return;
    }
    for (unsigned i = 0; i < instances.size(); ++i)
      for (unsigned lane = 0; lane < instances[i].multiplicity(); ++lane)
        visit(i, lane);
  }
  // Observation slots this module's own Rules reach, and those of the whole
  // instance tree below it.
  unsigned ownSites = 0, subtreeSites = 0;
  // Only the owning subtree prepares Queue requests, never a borrower.
  bool collectsQueues = false;

  // "::a::b::C", spelled from the global namespace so that no name of the
  // design captures it.
  std::string qualifiedName() const;
};

// One slot of the Runtime's observation table: one value of one observation
// in one instance.
struct Slot {
  // The path from the root, such as "root/fast".
  std::string instance;
  // JSON text of the observation this slot belongs to.
  std::string registration, site, spec;
  // The instance, then the keys of the observation's definition.
  std::uint64_t ownerKey = 0, registrationKey = 0, siteKey = 0;
  unsigned groupIndex = 0, groupSize = 1;
  // A log without a payload reaches its slot without publishing a value.
  bool carriesValue = true;
  unsigned width = 1;
  // The Runtime keeps a one-bit value apart from wider ones when it
  // serializes an event.
  bool isBool() const { return carriesValue && width == 1; }
};

// What the analysis reads off one verified package. It borrows the package's
// operations and values, and lives as long as the emission.
struct CppModel {
  bool staticLoopReuse = true;
  // One bound execution plan shared by the module and system emitters.
  std::shared_ptr<TypedPlan> hierarchy;
  // An external driver may have no business pins. Driver choice is independent
  // of the representation selected for the model body.
  std::optional<PortModel> ports;
  unsigned rootModule = 0;
  std::string resetSemantics = "strict";
  // The package's provenance table, where observations resolve their sites.
  mlir::ArrayAttr sourceSites;
  // Same indices and callee-before-caller order as StructuredProgram::definitions.
  llvm::SmallVector<Module, 0> modules;
  // The Runtime's observation table, in instance order.
  llvm::SmallVector<Slot, 0> slots;
};

} // namespace acir::gfir_to_cpp

#endif
