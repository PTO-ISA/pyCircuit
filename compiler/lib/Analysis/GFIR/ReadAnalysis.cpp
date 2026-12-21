// SPDX-License-Identifier: BSD-3-Clause
#include "Analysis/GFIR/ReadAnalysis.h"
#include "mlir/Interfaces/SideEffectInterfaces.h"
#include <utility>

using namespace mlir;

namespace acir::gfir {

ReadAnalysis::ReadAnalysis(const StructuredProgram &program) {
  // Definitions and local Methods are both in callee-before-caller order.
  // Reuse those orders and bindings without expanding a single call.
  for (const auto &def : program.definitions) {
    if (!def.clocked)
      continue;
    const auto &plan = *def.clocked;
    auto bind = [&](Operation *site, Operation *target) {
      if (!plan.dataCaptureUses.contains(site) &&
          !cast<CallOp>(site).getBindingsAttr())
        targets.try_emplace(site, target);
    };
    for (auto [site, index] : plan.methodCalls)
      bind(site, plan.methods[index]);
    for (const auto &[site, child] : plan.childMethodCalls)
      bind(site, program.definitions[child.definition].clocked->methods[child.method]);

    for (unsigned index : plan.methodOrder) {
      auto method = plan.methods[index];
      MethodAccess access;
      // sampledMethods counts entry into a nested Method even when it
      // only reads state. Inspect the actual transitive effects instead.
      if (!method.getWritableAttr() && summarize(plan, method, access))
        summaries.try_emplace(method, std::move(access));
    }
  }
}

bool ReadAnalysis::summarize(const StructuredClocked &plan, MethodOp method,
                             MethodAccess &access) const {
  for (Operation &op : method.getBody().front()) {
    if (isa<GuardOp, EffectOp>(op) || plan.dataCaptureUses.contains(&op))
      return false;
    if (isa<YieldOp>(op))
      continue;
    if (isa<ReadOp, WriteOp>(op)) {
      auto state = plan.stateAccesses.find(&op);
      if (state == plan.stateAccesses.end())
        return false;
      auto &set = isa<ReadOp>(op) ? access.reads : access.writes;
      set.insert(plan.variables[state->second]);
    } else if (auto call = dyn_cast<CallOp>(op)) {
      auto *nested = lookup(call);
      if (!nested)
        return false;
      access.reads.insert(nested->reads.begin(), nested->reads.end());
      access.writes.insert(nested->writes.begin(), nested->writes.end());
    } else if (op.getNumRegions() || !isPure(&op)) {
      return false;
    }
  }
  return true;
}

const MethodAccess *ReadAnalysis::lookup(CallOp call) const {
  auto it = summaries.find(targets.lookup(call));
  return it == summaries.end() ? nullptr : &it->second;
}

} // namespace acir::gfir
