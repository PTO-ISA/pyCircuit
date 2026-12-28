// SPDX-License-Identifier: BSD-3-Clause
#pragma once

#include "pycircuit/Dialect/GFIR/GFIROps.h"
#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/StringMap.h"
#include <optional>
#include <vector>

namespace acir::ac { class HardwareAnalysis; }
namespace acir::gfir {

struct StructuredDefinition;
struct StructuredProgram;

// A declaration identifies a group within one definition. Its enclosing
// module names inputs, expressions and forwarded formals owned by that module.
using InstanceGroupId = mlir::Operation *;
using StaticIndexMapId = unsigned;

// Dense lanes, not logical array coordinates. Empty indices mean identity.
// A select may choose a different SSA driver at each consumer lane.
struct StaticIndexMap {
  std::vector<unsigned> indices, sources;
  bool identity() const { return indices.empty(); }
  unsigned lane(unsigned i) const { return identity() ? i : indices[i]; }
  unsigned source(unsigned i) const { return sources.empty() ? 0 : sources[i]; }
  bool operator==(const StaticIndexMap &) const = default;
};

struct ReferenceConnection {
  unsigned input;
  InstanceOp local;
  std::optional<unsigned> formal; // Forwarded from the enclosing module.
};

struct ValueConnection {
  CallOp call; // Also distinguishes the native raw_in and raw_out pins.
  unsigned input;
  mlir::Value value() const { return call->getOperand(input); }
};

// Each direction is optional. A missing pin has no SSA value.
struct RawQueuePins {
  mlir::Value valid, data, take;
};

struct Connection {
  InstanceGroupId consumer;
  InstanceGroupId provider;
  StaticIndexMapId mapping;
  std::vector<ReferenceConnection> references;
  std::vector<ValueConnection> values;
};

/// Owned by one definition. Reverse indices point into the groups, never
/// into another occurrence's storage. Binding does not imply a Work edge.
class ConnectionPlan {
public:
  struct Slot { unsigned group, offset; };
  llvm::ArrayRef<Connection> connections() const { return groups; }
  llvm::ArrayRef<Slot> references(InstanceGroupId child) const;
  const ReferenceConnection &reference(Slot slot) const {
    return groups[slot.group].references[slot.offset];
  }
  const StaticIndexMap &mapping(Slot slot) const {
    return maps[groups[slot.group].mapping];
  }
  const StaticIndexMap &mapping(StaticIndexMapId id) const { return maps[id]; }
  const StaticIndexMap &selection(mlir::Operation *get) const {
    return maps[selections.at(get)];
  }
  llvm::ArrayRef<Slot> inputs(InstanceGroupId child) const;
  mlir::Value value(Slot slot) const {
    return groups[slot.group].values[slot.offset].value();
  }
  mlir::Value input(InstanceGroupId child, unsigned ordinal) const;
  RawQueuePins rawQueue(InstanceGroupId child) const;

private:
  struct Ports { std::vector<Slot> refs, values; };
  struct RawSlots { std::optional<Slot> valid, data, take; };
  std::vector<Connection> groups;
  std::vector<StaticIndexMap> maps;
  llvm::DenseMap<InstanceGroupId, Ports> ports;
  llvm::DenseMap<InstanceGroupId, RawSlots> rawQueues;
  llvm::DenseMap<mlir::Operation *, StaticIndexMapId> selections;
  friend struct ConnectionBuilder;
};

// Validate symbols and nominal types before graph calls are consumed.
// Resolve dense lane numbers only after construction has been checked.
struct ReferenceActual {
  InstanceOp child;
  ReferenceConnection binding;
  mlir::ArrayAttr indices;
};
mlir::LogicalResult resolveReferences(ModuleOp module, ac::HardwareAnalysis &hardware,
                                      const llvm::StringMap<InstanceOp> &instances,
                                      llvm::SmallVectorImpl<ReferenceActual> &out);
mlir::LogicalResult bindConnections(StructuredDefinition &definition,
                                    const StructuredProgram &program,
                                    llvm::ArrayRef<ReferenceActual> actuals);

} // namespace acir::gfir
