// SPDX-License-Identifier: BSD-3-Clause
#include "Target/GFIRToCpp/Model/TypedPlan.h"
#include "pycircuit/Analysis/GFIR/ConstructionPlan.h"
#include "llvm/ADT/DenseSet.h"
#include "llvm/ADT/StringSet.h"

using namespace mlir;
namespace acir::gfir_to_cpp {
namespace {
void planInstanceIdentity(Module &module, const gfir::ConstructionPlan &plan) {
  // Splice each loop's bindings at its first declaration in the module.
  // Scalars retain their names and their position relative to each loop.
  llvm::DenseMap<Operation *, unsigned> children, groups;
  llvm::StringSet<> used;
  for (auto [i, child] : llvm::enumerate(module.instances)) {
    children[child.declaration] = i;
    if (child.coordinates.empty())
      used.insert(child.symbol);
    else
      child.laneNames.resize(child.multiplicity());
  }
  for (auto [id, group] : llvm::enumerate(plan.instanceGroups))
    for (auto &entry : group)
      groups.try_emplace(entry.declaration, id);

  llvm::StringMap<unsigned> next;
  llvm::DenseSet<unsigned> emitted;
  for (auto [i, child] : llvm::enumerate(module.instances)) {
    auto found = groups.find(child.declaration);
    if (found == groups.end()) {
      for (unsigned lane = 0; lane < child.multiplicity(); ++lane)
        module.instanceOrder.emplace_back(i, lane);
      continue;
    }
    if (!emitted.insert(found->second).second)
      continue;
    for (const auto &entry : plan.instanceGroups[found->second]) {
      auto it = children.find(entry.declaration);
      if (it == children.end())
        continue;
      auto &instance = module.instances[it->second];
      auto &name = instance.laneNames[entry.lane];
      if (!name.empty())
        continue;
      std::string stem = entry.source.str();
      if (entry.element)
        stem += "_" + std::to_string(*entry.element);
      auto &ordinal = next[stem];
      do {
        name = ordinal ? stem + "__" + std::to_string(ordinal) : stem;
        ++ordinal;
      } while (!used.insert(name).second);
      module.instanceOrder.emplace_back(it->second, entry.lane);
    }
  }
}
} // namespace

void planStaticStorage(CppModel &model, unsigned index,
                       const gfir::StructuredDefinition &def) {
  auto &module = model.modules[index];
  auto &layout = model.hierarchy->bindings[index].layout;
  if (auto &plan = def.construction) {
    unsigned id = 0;
    for (auto &child : module.instances) {
      if (auto domain = plan->domain(child.declaration)) {
        child.coordinates = domain->active;
        child.bankName = "bank_" + model.modules[child.definition].className +
                       "_" + std::to_string(id++);
        child.member = child.bankName + "[lane]";
      }
    }
    planInstanceIdentity(module, *plan);
    if (!def.clocked)
      return;
    llvm::StringSet<> names;
    for (auto &fifo : def.clocked->fifos)
      names.insert(identifier(gfir::InstanceOp(fifo.instance).getSymName()));
    unsigned number = 0;
    for (auto &fifo : def.clocked->fifos) {
      if (auto domain = plan->domain(fifo.instance)) {
        std::string key = "bank_" + std::to_string(number++);
        while (!names.insert(key).second)
          key += "_q";
        layout.indexedQueues.try_emplace(fifo.instance,
            StaticLayout::Storage{key, unsigned(domain->active.size())});
      }
    }
  }
}
} // namespace acir::gfir_to_cpp
