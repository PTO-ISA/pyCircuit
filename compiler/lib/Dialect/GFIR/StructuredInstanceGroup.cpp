// SPDX-License-Identifier: BSD-3-Clause

#include "pycircuit/Dialect/GFIR/StructuredProgram.h"
#include "llvm/ADT/SmallPtrSet.h"
#include <tuple>

using namespace mlir;

namespace acir::gfir {
namespace {

// Struct assembly and field selection forward an already resolved leaf.
// Do not trace through arithmetic, table indexing or conditional availability.
unsigned sourceLeaf(const StructuredDefinition &parent, unsigned index) {
  while (true) {
    const auto &wire = parent.wires[index];
    if (wire.dependencies.size() != 1 ||
        !isa_and_nonnull<ac::StructCreateOp, ac::StructGetOp>(
            wire.endpoint.value.getDefiningOp()))
      return index;
    index = wire.dependencies.front();
  }
}

// Only the receiver can vary. For a FIFO the field offset and the entire
// resource contract matter, even when two projected fields have equal widths.
bool sameProjection(const StructuredDefinition &parent, const StructuredWire &a,
                    const StructuredWire &b) {
  if (a.call && b.call)
    return a.call->definition == b.call->definition && a.call->output == b.call->output &&
           a.dependencies == b.dependencies;
  if (!a.fifoQuery || !b.fifoQuery || a.fifoQuery->second != b.fifoQuery->second ||
      a.low != b.low || a.width != b.width)
    return false;
  const auto &left = parent.clocked->fifos[a.fifoQuery->first];
  const auto &right = parent.clocked->fifos[b.fifoQuery->first];
  return left.element == right.element && left.depth == right.depth &&
         left.latency == right.latency && left.downstreamPop == right.downstreamPop;
}

} // namespace

std::optional<StructuredInstanceGroup>
bindStructuredInstances(const StructuredProgram &program, const StructuredDefinition &parent,
                        ArrayRef<unsigned> calls) {
  const unsigned first = parent.firstClockedCallNode();
  if (calls.size() < 2 || program.namedClockDomains || parent.explicitDomains ||
      !parent.childStates.empty() || !parent.incomingStates.empty() || parent.hasChecks() ||
      llvm::any_of(calls, [&](unsigned node) {
        return node < first || node - first >= parent.clockedCalls.size();
      }))
    return std::nullopt;
  unsigned callee = parent.clockedCalls[calls.front() - first].definition;
  const auto &child = program.definitions[callee];
  if (!child.inputAvailability.empty() || !child.incomingStates.empty())
    return std::nullopt;

  StructuredInstanceGroup group;
  group.inputs.resize(child.preparationInputs.size());
  llvm::SmallPtrSet<Operation *, 16> seen;
  for (unsigned node : calls) {
    const auto &call = parent.clockedCalls[node - first];
    if (call.definition != callee || call.domainInputs ||
        call.dependencies.size() != group.inputs.size() || !seen.insert(call.receiver).second)
      return std::nullopt;
    group.receivers.push_back(call.receiver);
    for (auto [i, actual] : llvm::enumerate(call.dependencies))
      group.inputs[i].wires.push_back(actual);
  }

  // The scalar schedule captures a shared leaf once. An indexed loop would
  // re-read it per consumer. Count across columns as well as receivers, using
  // the resource and field, since raw_status and raw_out can alias.
  llvm::DenseSet<std::tuple<Operation *, unsigned, unsigned, unsigned>> projections;
  for (auto &input : group.inputs) {
    if (llvm::all_equal(input.wires)) {
      input.wires.resize(1);
      continue;
    }
    for (unsigned &actual : input.wires) {
      actual = sourceLeaf(parent, actual);
      const auto &source = parent.wires[actual];
      if (!isa<ac::BitsType>(source.type) ||
          (!parent.wireAvailability.empty() && !parent.wireAvailability[actual].empty()))
        return std::nullopt;
      if (isa_and_nonnull<ac::BitsConstantOp, ac::BitsConstant4Op>(
              source.endpoint.value.getDefiningOp()))
        continue;
      if (source.call) {
        const auto &producer = program.definitions[source.call->definition];
        if (producer.outputs[source.call->output].requiresPreparation ||
            !projections.insert({source.call->receiver, source.call->output, 0, 0}).second)
          return std::nullopt;
      } else if (source.fifoQuery) {
        auto [fifo, query] = *source.fifoQuery;
        const auto &resource = parent.clocked->fifos[fifo];
        if ((query == StructuredFifoQuery::Ready && resource.downstreamPop) ||
            !projections.insert({resource.instance, unsigned(query), source.low, source.width})
                 .second)
          return std::nullopt;
      } else {
        return std::nullopt;
      }
      if (input.projection && !sameProjection(parent, parent.wires[*input.projection], source))
        return std::nullopt;
      input.projection = actual;
    }
  }
  // Pure gathering into a temporary array does not remove any input traffic.
  if (projections.empty())
    return std::nullopt;
  return group;
}

} // namespace acir::gfir
