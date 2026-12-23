#include "Dialect/GFIR/StructuredClocked.h"
#include "Dialect/ACIR/ACIRSourceContracts.h"
#include "Dialect/ACIR/SourceProvenance.h"
#include "mlir/IR/Builders.h"
#include "mlir/IR/SymbolTable.h"

#include "llvm/ADT/DenseSet.h"
#include "llvm/ADT/ScopeExit.h"
#include "llvm/ADT/StringMap.h"
#include "llvm/ADT/StringSet.h"
#include "llvm/ADT/StringSwitch.h"
#include "llvm/Support/MathExtras.h"
#include <algorithm>
#include <limits>

using namespace mlir;

namespace acir::gfir::detail {
FailureOr<StructuredWritePath>
describeStateFields(const ac::HardwareAnalysis &hardware,
                    ac::detail::SourceCheckBudget &budget, Type type,
                    ArrayAttr fields, Operation *op) {
  StructuredWritePath path{fields, {}, 0, 0};
  uint64_t low = 0;
  for (Attribute raw : fields) {
    auto structure = dyn_cast<ac::StructType>(type);
    auto declaration = structure ? hardware.lookupStruct(structure) : ac::StructOp();
    if (!declaration)
      return op->emitOpError("field path requires a declared Struct at every step");
    if (failed(budget.debit(declaration.getFields().size(), op)))
      return failure();
    Type selected;
    uint64_t offset = 0;
    for (Attribute item : llvm::reverse(declaration.getFields())) {
      auto field = cast<DictionaryAttr>(item);
      Type fieldType = field.getAs<TypeAttr>("type").getValue();
      if (field.getAs<StringAttr>("name") == raw) {
        selected = fieldType;
        break;
      }
      auto width = hardware.getPackedWidth(fieldType, {}, op);
      if (failed(width) || *width > std::numeric_limits<unsigned>::max() - offset)
        return op->emitOpError("field path exceeds the supported packed width");
      offset += *width;
    }
    if (!selected)
      return op->emitOpError("field path names an undeclared Struct field");
    if (offset > std::numeric_limits<unsigned>::max() - low)
      return op->emitOpError("field path exceeds the supported packed width");
    low += offset;
    type = selected;
    path.types.push_back(type);
  }
  auto width = hardware.getPackedWidth(type, {}, op);
  if (failed(width) || *width > std::numeric_limits<unsigned>::max() - low)
    return op->emitOpError("field path exceeds the supported packed width");
  path.low = low;
  path.width = *width;
  return path;
}

namespace {

using Access = StructuredFifoAccess;

LogicalResult verifyPayloadConstraint(Operation *site, Type type,
                                      const ac::HardwareAnalysis &hardware) {
  auto constraint = site->getAttr("ac.payload_constraint");
  if (!constraint)
    return success();
  Operation *owner = isa<PrimitiveOp>(site) ? site : site->getParentOp();
  return ac::detail::verifySourceCallHardwareConstraint(
      constraint, type, hardware, owner, site, "GFIR payload");
}

bool isBitOne(const ac::HardwareAnalysis &hardware, Type type, Operation *op) {
  auto width = hardware.getPackedWidth(type, {}, op);
  return isa<ac::BitsType>(type) && succeeded(width) && *width == 1;
}

LogicalResult verifyValueType(const ac::HardwareAnalysis &hardware, Type type,
                              Operation *site, unsigned maxTableRank = 0) {
  if (auto table = dyn_cast<ac::TableType>(type); maxTableRank && table) {
    if (table.getShape().empty() || table.getShape().size() > maxTableRank)
      return site->emitOpError("clocked GFIR Table exceeds supported rank ")
             << maxTableRank;
    auto size = hardware.getTableSize(table, {}, site);
    if (failed(size) || *size == 0)
      return failure();
    return verifyValueType(hardware, table.getElementType(), site);
  }
  if (!isa<ac::BitsType, ac::StructType, ac::EnumType>(type))
    return site->emitOpError("clocked GFIR requires a closed hardware value type");
  auto leaves = hardware.getLeaves(type, {}, site);
  if (failed(leaves))
    return failure();
  if (leaves->empty() || llvm::any_of(*leaves, [](const ac::PackedLeaf &leaf) {
        return !isStructuredLeaf(leaf.type) || leaf.width == 0 ||
               leaf.width > std::numeric_limits<unsigned>::max() - leaf.low;
      }))
    return site->emitOpError("clocked GFIR value has an unsupported layout");
  return success();
}

LogicalResult verifyInitializer(Value root, Operation *site,
                                ac::detail::SourceCheckBudget &budget) {
  SmallVector<Value> pending{root};
  llvm::DenseSet<Value> visited;
  while (!pending.empty()) {
    Value current = pending.pop_back_val();
    if (!visited.insert(current).second)
      continue;
    auto *op = current.getDefiningOp();
    if (!isa_and_nonnull<ac::BitsConstantOp, ac::BitsConstant4Op, ac::EnumCreateOp,
                         ac::StructCreateOp, ac::TableCreateOp,
                         ac::TableSplatOp>(op))
      return site->emitOpError("initializer requires a closed constant value");
    if (failed(budget.debit(1 + op->getNumOperands(), site)))
      return failure();
    pending.append(op->operand_begin(), op->operand_end());
  }
  return success();
}

struct FifoPaths {
  llvm::SmallDenseSet<unsigned> pushes, pops, precedingPops;
};

struct BodyUses {
  SmallVector<std::pair<unsigned, uint64_t>> methods;
  SmallVector<unsigned> states, writes;
  SmallVector<unsigned> formalWrites;
  SmallVector<CallOp> forwardingCalls;
  llvm::SmallDenseSet<unsigned> childStates;
  FifoPaths fifoPaths;
  uint64_t expandedWork = 0;
  uint64_t sampledControls = 0;
  uint64_t effects = 0;
  unsigned nestedDepth = 0;
  bool hasGuard = false;
};

class ClockedAnalyzer {
public:
  ClockedAnalyzer(ModuleOp module, const ac::HardwareAnalysis &hardware,
                  ac::detail::SourceCheckBudget &budget, NestedCallBinder bindNested)
      : module(module), hardware(hardware), budget(budget), bindNested(bindNested),
        hierarchy(module->getParentOfType<mlir::ModuleOp>()->hasAttr(
            "gfir.hierarchy")) {}
  FailureOr<StructuredClocked> run(ClockedCallBinder bindCalls);

private:
  LogicalResult collect();
  LogicalResult bindState(Operation *op, FlatSymbolRefAttr target, Value value,
                          Value index, BodyUses *body, bool write);
  LogicalResult bindMethod(CallOp call, BodyUses &body);
  LogicalResult bindFifo(CallOp call, std::optional<unsigned> rule,
                        FifoPaths *paths = nullptr);
  LogicalResult bindRawMemory(CallOp call, unsigned index);
  LogicalResult bindTransactionMemory(CallOp call, unsigned index, unsigned rule);
  LogicalResult verifyBody(Operation *owner, Block &block, BodyUses &uses,
                           std::optional<unsigned> rule);
  LogicalResult mergeUses(BodyUses &into, const BodyUses &from, Operation *site,
                          uint64_t repetitions = 1);
  LogicalResult resolveMethodEffects();
  LogicalResult resolveBranchWrites();
  LogicalResult resolveRuleEffects(ArrayRef<StructuredChildState> childStates);

  ModuleOp module;
  const ac::HardwareAnalysis &hardware;
  ac::detail::SourceCheckBudget &budget;
  NestedCallBinder bindNested;
  const bool hierarchy;
  StructuredClocked plan;
  llvm::StringMap<unsigned> variables, fifos, memories, methods;
  SmallVector<BodyUses, 0> methodUses, ruleUses;
};

LogicalResult ClockedAnalyzer::collect() {
  llvm::StringMap<unsigned> ruleIndices;
  for (Operation &op : module.getBody().front()) {
    if (auto var = dyn_cast<VarOp>(op)) {
      if (failed(verifyAttributes(var, {"sym_name", "ac.payload_constraint",
                                        "gfir.table_kind", "gfir.table_pattern"})) ||
          failed(verifyValueType(hardware, var.getInitial().getType(), var, /*maxTableRank=*/1)) ||
          failed(verifyPayloadConstraint(var, var.getInitial().getType(), hardware)) ||
          failed(verifyInitializer(var.getInitial(), var, budget)))
        return failure();
      if (Value reset = var.getResetValue();
          reset && failed(verifyInitializer(reset, var, budget)))
        return failure();
      variables.try_emplace(var.getSymName(), plan.variables.size());
      plan.variables.push_back(var);
    } else if (auto instance = dyn_cast<InstanceOp>(op)) {
      auto primitive = dyn_cast_or_null<PrimitiveOp>(
          hardware.lookupDefinition(instance.getCalleeAttr().getValue()));
      if (!primitive)
        continue;
      auto element = primitive->getAttrOfType<TypeAttr>("element").getValue();
      if (failed(verifyPayloadConstraint(instance, element, hardware)))
        return failure();
      if (primitive.getNativeKind() == "memory") {
        auto memory = describeRawMemory(primitive, hardware);
        if (failed(memory))
          return failure();
        memory->instance = instance;
        memories.try_emplace(instance.getSymName(), plan.memories.size());
        plan.memories.push_back(*memory);
        continue;
      }
      auto *definition = primitive.getOperation();
      fifos.try_emplace(instance.getSymName(), plan.fifos.size());
      plan.fifos.push_back({
          instance, element,
          definition->getAttrOfType<IntegerAttr>("depth").getValue().getZExtValue(),
          definition->getAttrOfType<IntegerAttr>("latency").getValue().getZExtValue(),
          definition->getAttrOfType<StringAttr>("ready_policy").getValue() ==
              "downstream_pop", {}, {}, {}, {}});
    } else if (auto method = dyn_cast<MethodOp>(op)) {
      methods.try_emplace(method.getSymName(), plan.methods.size());
      plan.methods.push_back(method);
    } else if (auto rule = dyn_cast<RuleOp>(op)) {
      ruleIndices.try_emplace(rule.getSymName(), plan.rules.size());
      auto &record = plan.rules.emplace_back();
      record.operation = rule;
    }
  }
  for (auto result : module.getBody().front().getOps<ResultOp>())
    plan.rules[ruleIndices.lookup(result.getRuleAttr().getValue())]
        .resultUses.push_back(result);
  return success();
}

LogicalResult ClockedAnalyzer::bindRawMemory(CallOp call, unsigned index) {
  auto &memory = plan.memories[index];
  if (failed(verifyAttributes(call, {"receiver", "interface"})))
    return failure();
  if (memory.transactional || call.getInterfaceAttr().getValue() != "raw" || memory.raw)
    return call.emitOpError("Memory requires a single raw graph binding");
  auto inputs = call.getInputs().getTypes();
  auto outputs = call.getOutputs().getTypes();
  if (inputs.size() != memory.writeOffset() + 4 ||
      outputs.size() != memory.readPorts())
    return call.emitOpError("raw Memory binding has the wrong port count");
  auto bits = [&](unsigned argument, unsigned width) {
    Type type = inputs[argument];
    auto actual = hardware.getPackedWidth(type, {}, call);
    return isa<ac::BitsType>(type) && succeeded(actual) && *actual == width;
  };
  if (memory.asynchronous()) {
    if (!bits(0, memory.addressWidth))
      return call.emitOpError("byte Memory read address must match the declared depth");
  } else {
    for (unsigned port = 0; port < memory.readPorts(); ++port)
      if (!bits(2 * port, 1) || !bits(2 * port + 1, memory.addressWidth))
        return call.emitOpError("Memory read pins must match the declared depth");
  }
  unsigned write = memory.writeOffset();
  if (!bits(write, 1) || !bits(write + 1, memory.addressWidth) ||
      !ac::areEquivalentHardwareTypes(inputs[write + 2], memory.element) ||
      !bits(write + 3, memory.maskWidth) ||
      !llvm::all_of(outputs, [&](Type type) {
        return ac::areEquivalentHardwareTypes(type, memory.element);
      }))
    return call.emitOpError("Memory write pins and read payload must match its layout");
  memory.raw = call;
  plan.memoryCalls.try_emplace(call, index);
  return success();
}

LogicalResult ClockedAnalyzer::bindTransactionMemory(CallOp call, unsigned index,
                                                    unsigned rule) {
  auto &memory = plan.memories[index];
  if (!memory.transactional || !call.getInterfaceAttr())
    return call.emitOpError("Rule Memory access requires a transaction declaration");
  StringRef name = call.getInterfaceAttr().getValue();
  StructuredMemoryAccess access;
  unsigned port = 0;
  if (name == "read" && memory.asynchronous()) {
    access = StructuredMemoryAccess::Read;
  } else if (name == "request0" || name == "request1") {
    access = StructuredMemoryAccess::Request;
    port = name == "request1";
  } else if (name == "result0" || name == "result1") {
    access = StructuredMemoryAccess::Result;
    port = name == "result1";
  } else if (name == "write") {
    access = StructuredMemoryAccess::Write;
  } else {
    return call.emitOpError("unknown transaction Memory interface");
  }
  if (memory.asynchronous() && access != StructuredMemoryAccess::Read &&
      access != StructuredMemoryAccess::Write)
    return call.emitOpError("byte Memory requires read or write");
  if (port >= memory.readPorts())
    return call.emitOpError("Memory read port is not declared");
  auto inputs = call.getInputs().getTypes();
  auto outputs = call.getOutputs().getTypes();
  auto bits = [&](unsigned i, unsigned width) {
    if (i >= inputs.size() || !isa<ac::BitsType>(inputs[i]))
      return false;
    auto actual = hardware.getPackedWidth(inputs[i], {}, call);
    return succeeded(actual) && *actual == width;
  };
  if (access == StructuredMemoryAccess::Read) {
    if (inputs.size() != 1 || !bits(0, memory.addressWidth) || outputs.size() != 1 ||
        !ac::areEquivalentHardwareTypes(outputs.front(), memory.element))
      return call.emitOpError("Memory read requires (address) -> element");
  } else if (access == StructuredMemoryAccess::Result) {
    if (!inputs.empty() || outputs.size() != 1 ||
        !ac::areEquivalentHardwareTypes(outputs.front(), memory.element))
      return call.emitOpError("Memory result requires () -> element");
  } else if (access == StructuredMemoryAccess::Request) {
    if (inputs.size() != 1 || !outputs.empty() || !bits(0, memory.addressWidth))
      return call.emitOpError("Memory request requires (address) -> ()");
  } else {
    if (inputs.size() != 3 || !outputs.empty() || !bits(0, memory.addressWidth) ||
        !ac::areEquivalentHardwareTypes(inputs[1], memory.element) ||
        !bits(2, memory.maskWidth))
      return call.emitOpError("Memory write requires (address, element, mask) -> ()");
  }
  if (access == StructuredMemoryAccess::Read)
    plan.rules[rule].readsByteMemory = true;
  plan.transactionMemoryCalls.try_emplace(call, StructuredMemoryUse{index, access, port, rule});
  return success();
}

LogicalResult ClockedAnalyzer::bindState(Operation *op, FlatSymbolRefAttr target,
                                          Value value, Value index,
                                          BodyUses *body, bool write) {
  if (failed(verifyAttributes(op, write ? ArrayRef<StringRef>{"state", "fields", "row_fields"}
                                       : ArrayRef<StringRef>{"state"})))
    return failure();
  auto found = variables.find(target.getValue());
  if (found == variables.end()) {
    auto method = op->getParentOfType<MethodOp>();
    auto writable = method ? method.getWritableAttr() : DictionaryAttr();
    auto formal = writable ? writable.getAs<IntegerAttr>(target.getValue()) : IntegerAttr();
    if (!body || !formal)
      return op->emitOpError("state must resolve to a local variable or writable formal");
    unsigned ordinal = formal.getValue().getZExtValue();
    if (index || op->hasAttr("fields") ||
        !ac::areEquivalentHardwareTypes(value.getType(),
                                        method.getFunctionType().getInput(ordinal)))
      return op->emitOpError("formal access must match the complete bound payload");
    plan.formalAccesses.try_emplace(op, ordinal);
    if (write)
      body->formalWrites.push_back(ordinal);
    return success();
  }
  auto ordinal = found->second;
  Type type = plan.variables[ordinal].getInitial().getType();
  if (auto fields = op->getAttrOfType<ArrayAttr>("fields")) {
    auto path = describeStateFields(hardware, budget, type, fields, op);
    if (failed(path))
      return failure();
    type = path->types.back();
    plan.writePaths.try_emplace(op, std::move(*path));
  }
  if (index) {
    auto table = dyn_cast<ac::TableType>(type);
    if (!table || !isa<ac::BitsType>(index.getType()))
      return op->emitOpError("indexed state write requires Table and Bits index");
    auto rowFields = op->getAttrOfType<ArrayAttr>("row_fields");
    if (rowFields && table.getShape().size() != 1)
      return op->emitOpError("indexed row fields require a rank-one Table");
    if (!rowFields && plan.writePaths.contains(op) &&
        (table.getShape().size() != 1 || !isa<ac::BitsType>(table.getElementType())))
      return op->emitOpError("indexed field writes require a rank-one Bits Table");
    ac::HardwareBindings bindings;
    bindings.owner = op->getParentOfType<ModuleOp>();
    if (failed(hardware.verifySourceIndex(index, table, bindings, op,
                                          resolveRuleCapture,
                                          loopOrdinalLimit)))
      return failure();
    type = table.getElementType();
    if (rowFields) {
      auto path = describeStateFields(hardware, budget, type, rowFields, op);
      if (failed(path))
        return failure();
      type = path->types.back();
    }
  }
  if (!ac::areEquivalentHardwareTypes(value.getType(), type))
    return op->emitOpError("state access payload type does not match its target");
  plan.stateAccesses.try_emplace(op, ordinal);
  if (body) {
    body->states.push_back(ordinal);
    if (write)
      body->writes.push_back(ordinal);
  }
  return success();
}

LogicalResult ClockedAnalyzer::bindMethod(CallOp call, BodyUses &body) {
  auto interface = call.getInterfaceAttr();
  if (!interface)
    return call.emitOpError("self requires an interface name");
  auto found = methods.find(interface.getValue());
  if (found == methods.end())
    return call.emitOpError("self interface must resolve to a local gfir.method");
  auto callee = plan.methods[found->second];
  if (!matchesSignature(call, callee.getFunctionType()))
    return call.emitOpError("method operands and results must match its signature");
  auto bindings = call.getBindingsAttr();
  auto expected = callee.getWritableAttr();
  if ((bindings ? bindings.size() : 0) != (expected ? expected.size() : 0))
    return call.emitOpError("all and only writable Method formals require bindings");
  if (bindings) {
    auto caller = call->getParentOfType<MethodOp>();
    auto outer = caller ? caller.getWritableAttr() : DictionaryAttr();
    if (!outer)
      return call.emitOpError("self bindings must forward a declared writable formal");
    llvm::SmallDenseSet<unsigned> allowed, forwarded;
    for (auto row : expected)
      allowed.insert(cast<IntegerAttr>(row.getValue()).getValue().getZExtValue());
    auto &planBindings = plan.forwardedFormals[call];
    for (auto raw : bindings) {
      auto row = cast<DictionaryAttr>(raw);
      if (row.contains("fields") || row.contains("index_operand"))
        return call.emitOpError("self must forward the current writable view");
      unsigned formal = row.getAs<IntegerAttr>("ordinal").getValue().getZExtValue();
      auto owner = dyn_cast<FlatSymbolRefAttr>(row.getAs<SymbolRefAttr>("owner"));
      auto source = owner ? outer.getAs<IntegerAttr>(owner.getValue()) : IntegerAttr();
      if (!allowed.contains(formal) || !source)
        return call.emitOpError("self bindings must forward actual writable formals");
      unsigned actual = source.getValue().getZExtValue();
      if (!forwarded.insert(actual).second ||
          !ac::areEquivalentHardwareTypes(callee.getFunctionType().getInput(formal),
                                          caller.getFunctionType().getInput(actual)))
        return call.emitOpError("forwarded writable formals must be disjoint and type-matched");
      planBindings.emplace_back(formal, actual);
    }
    body.forwardingCalls.push_back(call);
  }
  body.methods.emplace_back(found->second, 1);
  plan.methodCalls.try_emplace(call, found->second);
  return success();
}

LogicalResult ClockedAnalyzer::bindFifo(CallOp call, std::optional<unsigned> rule,
                                       FifoPaths *paths) {
  auto interface = call.getInterfaceAttr();
  auto receiver = call.getReceiverAttr();
  if (!interface || !receiver)
    return call.emitOpError("FIFO calls require an instance and interface");
  auto found = fifos.find(receiver.getRootReference().getValue());
  if (found == fifos.end())
    return call.emitOpError("FIFO interface requires a local native FIFO instance");
  auto &fifo = plan.fifos[found->second];
  auto access = llvm::StringSwitch<std::optional<Access>>(interface.getValue())
                    .Case("raw_in", Access::RawIn).Case("raw_out", Access::RawOut)
                    .Case("raw_status", Access::Status).Case("in", Access::In)
                    .Case("out", Access::Out).Case("view", Access::View)
                    .Default(std::nullopt);
  if (!access)
    return call.emitOpError("unknown native FIFO interface");
  auto check = [&](TypeRange types, std::initializer_list<bool> payload) {
    if (types.size() != payload.size())
      return false;
    return llvm::all_of(llvm::zip(types, payload), [&](auto pair) {
      auto [type, data] = pair;
      return data ? ac::areEquivalentHardwareTypes(type, fifo.element)
                  : isBitOne(hardware, type, call);
    });
  };
  auto inputs = call.getInputs().getTypes();
  auto outputs = call.getOutputs().getTypes();
  auto duplicate = [&] { return call.emitOpError("Queue physical port conflict"); };
  switch (*access) {
  case Access::RawIn:
    if (paths || !check(inputs, {false, true}) || !check(outputs, {false}))
      return call.emitOpError("raw_in requires graph signature (bit, element) -> bit");
    if (fifo.rawInput || (!hierarchy && !fifo.producers.empty()))
      return duplicate();
    fifo.rawInput = call;
    break;
  case Access::RawOut:
    if (paths || !check(inputs, {false}) || !check(outputs, {false, true}))
      return call.emitOpError("raw_out requires graph signature (bit) -> (bit, element)");
    if (fifo.rawOutput || (!hierarchy && !fifo.consumers.empty()))
      return duplicate();
    fifo.rawOutput = call;
    break;
  case Access::Status:
    if (paths || !inputs.empty() || !check(outputs, {false, false, true}))
      return call.emitOpError("raw_status requires graph signature () -> (bit, bit, element)");
    break;
  case Access::In:
    if (!paths || !check(inputs, {true}) || !outputs.empty())
      return call.emitOpError("in requires Rule signature (element) -> ()");
    if (!hierarchy && (fifo.rawInput || !paths->pushes.insert(found->second).second))
      return duplicate();
    if (!rule)
      break; // The calling Rule may live in a different module.
    if (fifo.producers.empty() || fifo.producers.back() != *rule)
      fifo.producers.push_back(*rule);
    plan.rules[*rule].requirements.push_back(
        {found->second, true, paths->precedingPops.contains(found->second)});
    break;
  case Access::Out:
    if (!paths || !inputs.empty() || !check(outputs, {true}))
      return call.emitOpError("out requires Rule signature () -> element");
    if (!hierarchy && (fifo.rawOutput || !paths->pops.insert(found->second).second))
      return duplicate();
    if (!rule)
      break;
    if (fifo.consumers.empty() || fifo.consumers.back() != *rule)
      fifo.consumers.push_back(*rule);
    paths->precedingPops.insert(found->second);
    plan.rules[*rule].requirements.push_back({found->second, false, false});
    break;
  case Access::View:
    if (!paths || !inputs.empty() || !check(outputs, {true}))
      return call.emitOpError("view requires Rule signature () -> element");
    if (rule)
      plan.rules[*rule].requirements.push_back({found->second, false, false});
    break;
  }
  plan.fifoCalls.try_emplace(call, StructuredFifoUse{found->second, *access});
  return success();
}

LogicalResult ClockedAnalyzer::verifyBody(Operation *owner, Block &block,
                                         BodyUses &uses,
                                         std::optional<unsigned> rule) {
  bool isArm = isa<IfOp>(owner);
  bool isLoop = isa<LoopOp>(owner);
  bool inLoop = isLoop || bool(owner->getParentOfType<LoopOp>());
  if (isLoop && failed(verifyAttributes(owner, {"trip_count"})))
    return failure();
  if (isa<MethodOp>(owner) &&
      failed(verifyAttributes(owner, {"sym_name", "function_type", "writable"})))
    return failure();
  if (isa<RuleOp>(owner) && failed(verifyAttributes(owner, {"sym_name", "function_type"})))
    return failure();
  auto &fifoPaths = uses.fifoPaths;
  for (BlockArgument argument : block.getArguments().drop_front(isLoop ? 1 : 0))
    if (failed(verifyValueType(hardware, argument.getType(), owner,
                               isa<LoopOp, RuleOp, MethodOp>(owner) ? 1 : 0)))
      return failure();
  for (Operation &op : block) {
    if (inLoop) {
      auto call = dyn_cast<CallOp>(op);
      // In hierarchy mode a native Queue request inherits the enclosing
      // iteration count. Check port multiplicity on the bound transaction.
      bool queue = hierarchy && call && call.getReceiverAttr() &&
                   fifos.contains(call.getReceiverAttr().getRootReference().getValue());
      if (isa<GuardOp>(op) ||
          (call && !queue && (call.getReceiverAttr() || call.getRefReceiverAttr())))
        return op.emitOpError("fixed-range body requires local Method calls");
    }
    if (isLoop && isa<YieldOp>(op))
      return op.emitOpError("fixed-range body requires a step terminator");
    auto work = 1 + uint64_t(op.getNumOperands()) + op.getNumResults();
    if (failed(budget.debit(work, &op)))
      return failure();
    uses.expandedWork = ac::detail::SourceCheckBudget::add(uses.expandedWork, work);
    if (auto loop = dyn_cast<LoopOp>(op)) {
      if (failed(verifyAttributes(loop, {"trip_count"})))
        return failure();
      for (Type type : loop.getInitial().getTypes())
        if (failed(verifyValueType(hardware, type, loop, /*maxTableRank=*/1)))
          return failure();
      if (!isBitOne(hardware, loop.getResults().back().getType(), loop))
        return loop.emitOpError("natural completion result requires Bits1");
      BodyUses iteration;
      if (failed(verifyBody(loop, loop.getBody().front(), iteration, rule)))
        return failure();
      uint64_t count = loop.getTripCountAttr().getValue().getZExtValue();
      uint64_t expansion = ac::detail::SourceCheckBudget::multiply(count, iteration.expandedWork);
      if (failed(budget.debit(expansion, loop)))
        return failure();
      uses.expandedWork = ac::detail::SourceCheckBudget::add(uses.expandedWork, expansion);
      if (count != 0) {
        uses.states.append(iteration.states.begin(), iteration.states.end());
        uses.writes.append(iteration.writes.begin(), iteration.writes.end());
        uses.formalWrites.append(iteration.formalWrites);
        uses.hasGuard |= iteration.hasGuard;
        for (auto [method, calls] : iteration.methods)
          uses.methods.emplace_back(
              method, ac::detail::SourceCheckBudget::multiply(count, calls));
        uses.forwardingCalls.append(iteration.forwardingCalls);
        uses.sampledControls = ac::detail::SourceCheckBudget::add(
            uses.sampledControls,
            ac::detail::SourceCheckBudget::multiply(count, iteration.sampledControls));
        uses.effects = ac::detail::SourceCheckBudget::add(
            uses.effects, ac::detail::SourceCheckBudget::multiply(count, iteration.effects));
      }
    } else if (auto ordinal = dyn_cast<OrdinalBitsOp>(op)) {
      if (!isLoop || failed(verifyAttributes(ordinal, {})))
        return ordinal.emitOpError("requires a fixed-range body");
      auto width = hardware.getPackedWidth(ordinal.getValue().getType(), {}, ordinal);
      if (failed(width) || *width == 0 || *width > std::numeric_limits<unsigned>::max())
        return ordinal.emitOpError("ordinal requires a closed positive Bits width");
      uint64_t count = cast<LoopOp>(owner).getTripCountAttr().getValue().getZExtValue();
      if (count > 1 && *width < 64 && (count - 1) >> *width)
        return ordinal.emitOpError("Bits width cannot represent every range ordinal");
    } else if (auto read = dyn_cast<ReadOp>(op)) {
      if (failed(bindState(read, read.getStateAttr(), read.getValue(), {}, &uses, false)))
        return failure();
    } else if (auto update = dyn_cast<StructUpdateOp>(op)) {
      if (failed(verifyAttributes(update, {"fields"})))
        return failure();
      auto path = describeStateFields(hardware, budget, update.getRecord().getType(),
                                      update.getFields(), update);
      if (failed(path))
        return failure();
      if (!ac::areEquivalentHardwareTypes(path->types.back(), update.getValue().getType()))
        return update.emitOpError("replacement type does not match the selected field");
      if (failed(verifyValueType(hardware, update.getResult().getType(), update)))
        return failure();
    } else if (auto write = dyn_cast<WriteOp>(op)) {
      if (failed(bindState(write, write.getStateAttr(), write.getValue(),
                           write.getIndex(), &uses, true)))
        return failure();
    } else if (auto call = dyn_cast<CallOp>(op)) {
      if (failed(verifyAttributes(call, {"receiver", "ref_receiver", "interface",
                                         "bindings", "binding_type"})))
        return failure();
      if (hierarchy && !rule &&
          (call.getReceiverAttr() || call.getRefReceiverAttr())) {
        // A Method owns no transaction. Verify and retain its relative
        // accesses now, then bind them for each invoking Rule.
        auto callee = bindNested(plan, call);
        if (failed(callee))
          return failure();
        if (*callee) {
          using Budget = ac::detail::SourceCheckBudget;
          uses.expandedWork = Budget::add(uses.expandedWork, (*callee)->expandedWork);
          uses.sampledControls =
              Budget::add(uses.sampledControls, (*callee)->boundChecks);
          uses.nestedDepth = std::max(uses.nestedDepth, (*callee)->depth);
          uses.hasGuard |= (*callee)->hasGuard;
        } else {
          auto receiver = call.getReceiverAttr();
          if (!receiver || !fifos.contains(receiver.getRootReference().getValue()))
            return call.emitOpError("native resource access is limited to a Rule in this profile");
          if (call.getBindingsAttr())
            return call.emitOpError("writable formals require an ordinary Method receiver");
          if (failed(bindFifo(call, std::nullopt, &fifoPaths)))
            return failure();
          ++uses.sampledControls;
        }
      } else if (auto child = plan.childMethodCalls.find(call);
          child != plan.childMethodCalls.end()) {
        const auto &invocation = child->second;
        // Entering a bound Method is an ordered event in a selected arm,
        // including calls that would not otherwise need sampling.
        uses.sampledControls += invocation.requiresSampling || isArm;
        if (!invocation.formal && invocation.path.empty()) {
          const auto &effects = plan.directMethodEffects.find(invocation.method)->second;
          uses.states.append(effects.states);
          uses.writes.append(effects.writes);
        } else {
          for (auto [state, slot] : invocation.states)
            if (uses.childStates.insert(slot).second)
              plan.rules[*rule].childStates.push_back(slot);
        }
        for (const auto &binding : invocation.formals) {
          if (binding.local) {
            plan.boundVariables.insert(binding.slot);
            uses.states.push_back(binding.slot);
            if (binding.writes)
              uses.writes.push_back(binding.slot);
          } else if (uses.childStates.insert(binding.slot).second) {
            plan.rules[*rule].childStates.push_back(binding.slot);
          }
        }
      } else if (call.getRefReceiverAttr()) {
        // Rule bodies had their reference calls bound before this walk.
        return call.emitOpError(rule
            ? "module reference call must be bound to a Method of the formal's target"
            : "cross-instance Method calls inside a Method body are not supported");
      } else if (call.getReceiverAttr()) {
        if (call.getBindingsAttr())
          return call.emitOpError("writable formals require an ordinary Method receiver");
        if (!rule)
          return call.emitOpError("native resource access is limited to a Rule in this profile");
        auto memory = memories.find(call.getReceiverAttr().getRootReference().getValue());
        if (memory != memories.end()) {
          if (failed(bindTransactionMemory(call, memory->second, *rule)))
            return failure();
          uses.sampledControls += std::max<unsigned>(1, call.getInputs().size());
        } else {
          if (failed(bindFifo(call, rule, &fifoPaths)))
            return failure();
        }
      } else if (failed(bindMethod(call, uses))) {
        return failure();
      }
    } else if (auto effect = dyn_cast<EffectOp>(op)) {
      if ((!isArm && !isLoop && !isa<RuleOp, MethodOp>(owner)) ||
          failed(verifyAttributes(effect, {"kind", "message", "spec", "logical_owner", "source_site"})))
        return effect.emitOpError("effect requires an ordered Rule or Method body");
      ++uses.effects;
      if (effect.getKind() == "assert") {
        if (!isBitOne(hardware, effect.getValues().front().getType(), effect))
          return effect.emitOpError("assertion requires Bits1");
        if (rule)
          plan.rules[*rule].assertions.push_back(effect);
      } else {
        auto error = [&] { return effect.emitOpError(); };
        if (auto items = effect.getSpecAttr().getAs<ArrayAttr>("items");
            items && failed(budget.debit(items.size(), effect)))
          return failure();
        if (failed(ac::detail::verifySourceObservationSpec(
                effect.getKindAttr(), effect.getSpecAttr(), effect.getValues().size(), error)))
          return failure();
        for (Value value : effect.getValues()) {
          Type type = value.getType();
          if (!isa<ac::BitsType, ac::EnumType>(type))
            return effect.emitOpError("observation requires a scalar Bits or Enum value");
          auto width = hardware.getPackedWidth(type, {}, effect);
          if (failed(width))
            return failure();
          if (*width == 0 || *width > std::numeric_limits<unsigned>::max() ||
              (effect.getKind() == "report" && *width > 64))
            return effect.emitOpError("observation payload width exceeds Runtime capacity");
          if (failed(budget.debit(6 * (*width / 64 + (*width % 64 != 0)), effect)))
            return failure();
        }
        if (rule)
          plan.rules[*rule].observations.push_back({effect, {}, {}});
      }
    } else if (auto guard = dyn_cast<GuardOp>(op)) {
      if (failed(verifyAttributes(guard, {"ac.control_site"})))
        return failure();
      if (!isBitOne(hardware, guard.getPredicate().getType(), guard))
        return guard.emitOpError("guard requires one bit");
      uses.hasGuard = true;
      ++uses.sampledControls;
    } else if (auto branch = dyn_cast<IfOp>(op)) {
      if (failed(verifyAttributes(branch, {"ac.control_site"})))
        return failure();
      if (!isBitOne(hardware, branch.getPredicate().getType(), branch))
        return branch.emitOpError("condition requires one bit");
      for (Type type : branch.getResultTypes())
        if (failed(verifyValueType(hardware, type, branch, /*maxTableRank=*/1)))
          return failure();
      unsigned firstWrite = uses.writes.size();
      size_t firstCall = uses.methods.size();
      uint64_t earlierControls = uses.sampledControls;
      uint64_t earlierEffects = uses.effects;
      size_t firstObservation = rule ? plan.rules[*rule].observations.size() : 0;
      size_t firstAssertion = rule ? plan.rules[*rule].assertions.size() : 0;
      size_t firstResource = rule ? plan.rules[*rule].requirements.size() : 0;
      if (failed(budget.debit(fifoPaths.pushes.size() + fifoPaths.pops.size() +
                                  fifoPaths.precedingPops.size(), branch)))
        return failure();
      auto beforeBranch = fifoPaths;
      if (failed(verifyBody(branch, branch.getThenBody().front(), uses, rule)))
        return failure();
      auto afterThen = std::move(fifoPaths);
      fifoPaths = std::move(beforeBranch);
      if (failed(verifyBody(branch, branch.getElseBody().front(), uses, rule)))
        return failure();
      // A later write can collide with either arm. Guaranteed prior pop
      // credit, however, must be available through both arms.
      if (failed(budget.debit(afterThen.pushes.size() + afterThen.pops.size() +
                                  fifoPaths.precedingPops.size(), branch)))
        return failure();
      fifoPaths.pushes.insert(afterThen.pushes.begin(), afterThen.pushes.end());
      fifoPaths.pops.insert(afterThen.pops.begin(), afterThen.pops.end());
      llvm::SmallDenseSet<unsigned> precedingPops;
      for (unsigned fifo : fifoPaths.precedingPops)
        if (afterThen.precedingPops.contains(fifo))
          precedingPops.insert(fifo);
      fifoPaths.precedingPops = std::move(precedingPops);
      if (inLoop || uses.methods.size() != firstCall ||
          uses.sampledControls != earlierControls || uses.effects != earlierEffects ||
          (rule && (plan.rules[*rule].observations.size() != firstObservation ||
                    plan.rules[*rule].assertions.size() != firstAssertion ||
                    plan.rules[*rule].requirements.size() != firstResource))) {
        plan.checkedBranches.insert(branch);
        ++uses.sampledControls;
      }
      SmallVector<unsigned> written(uses.writes.begin() + firstWrite,
                                    uses.writes.end());
      if (failed(budget.debit(written.size(), branch)))
        return failure();
      plan.conditionalWrites.insert(written.begin(), written.end());
      plan.branchWrites.try_emplace(branch, std::move(written));
    } else if (auto step = dyn_cast<StepOp>(op)) {
      if (failed(verifyAttributes(step, {"operandSegmentSizes"})))
        return failure();
      if (step.getBreakIf()) {
        if (!isBitOne(hardware, step.getBreakIf().getType(), step))
          return step.emitOpError("break_if requires one bit");
        ++uses.sampledControls;
      }
    } else if (isa<YieldOp>(op)) {
      if (failed(verifyAttributes(&op, {})))
        return failure();
    } else {
      if (failed(verifyValueOperation(hardware, &op, "a clocked GFIR body")))
        return failure();
      if (isa<ac::TableMapOp, ac::TableMatchOp>(op)) {
        using Budget = ac::detail::SourceCheckBudget;
        auto &row = op.getRegion(0).front();
        uint64_t rowWork = row.getNumArguments();
        for (Operation &nested : row)
          rowWork = Budget::add(
              rowWork, 1 + uint64_t(nested.getNumOperands()) + nested.getNumResults());
        if (failed(budget.debit(rowWork, &op)))
          return failure();
        uses.expandedWork = Budget::add(uses.expandedWork, rowWork);
      }
      for (Type type : op.getResultTypes())
        if (failed(verifyValueType(hardware, type, &op, /*maxTableRank=*/2)))
          return failure();
    }
  }
  return success();
}

LogicalResult ClockedAnalyzer::mergeUses(BodyUses &into, const BodyUses &from,
                                        Operation *site, uint64_t repetitions) {
  if (failed(budget.debit(into.states.size() + into.writes.size() +
                              from.states.size() + from.writes.size(), site)))
    return failure();
  auto append = [](SmallVector<unsigned> &to, ArrayRef<unsigned> source) {
    to.append(source.begin(), source.end());
    llvm::sort(to);
    to.erase(std::unique(to.begin(), to.end()), to.end());
  };
  append(into.states, from.states);
  append(into.writes, from.writes);
  append(into.formalWrites, {});
  into.hasGuard |= from.hasGuard;
  using Budget = ac::detail::SourceCheckBudget;
  into.expandedWork = Budget::add(
      into.expandedWork, Budget::multiply(repetitions, from.expandedWork));
  into.sampledControls = Budget::add(
      into.sampledControls, Budget::multiply(repetitions, from.sampledControls));
  into.effects = Budget::add(into.effects, Budget::multiply(repetitions, from.effects));
  return success();
}

LogicalResult ClockedAnalyzer::resolveMethodEffects() {
  SmallVector<SmallVector<std::pair<unsigned, uint64_t>>> users(methodUses.size());
  SmallVector<unsigned> pending(methodUses.size()), order;
  for (auto [index, body] : llvm::enumerate(methodUses)) {
    pending[index] = body.methods.size();
    if (body.methods.empty())
      order.push_back(index);
    for (auto [callee, calls] : body.methods)
      users[callee].emplace_back(index, calls);
  }
  for (unsigned head = 0; head < order.size(); ++head) {
    unsigned done = order[head];
    for (auto [caller, calls] : users[done]) {
      if (failed(mergeUses(methodUses[caller], methodUses[done],
                           plan.methods[caller], calls)))
        return failure();
      if (--pending[caller] == 0)
        order.push_back(caller);
    }
  }
  if (order.size() != methodUses.size())
    return module.emitOpError("recursive GFIR methods are unsupported");
  plan.methodOrder = std::move(order);
  SmallVector<uint64_t> callableEntries(plan.methods.size());
  for (unsigned index : plan.methodOrder) {
    auto method = plan.methods[index];
    auto &body = methodUses[index];
    for (auto call : body.forwardingCalls) {
      const auto &callee = methodUses[plan.methodCalls.lookup(call)];
      for (auto [formal, actual] : plan.forwardedFormals.lookup(call))
        if (llvm::is_contained(callee.formalWrites, formal))
          body.formalWrites.push_back(actual);
    }
    if (failed(mergeUses(methodUses[index], BodyUses{}, method)))
      return failure();
    const auto &uses = methodUses[index];
    bool requiresSampling = uses.sampledControls != 0 || uses.effects != 0;
    if (requiresSampling)
      plan.sampledMethods.insert(index);
    using Budget = ac::detail::SourceCheckBudget;
    uint64_t entries = 1; // Callable entry.
    // verifyBody already authenticated every ordinary computation, including
    // pure Table regions. The call-order walk below closes their effects.
    unsigned depth = uses.nestedDepth + 1;
    for (auto [callee, calls] : uses.methods) {
      auto effects = plan.directMethodEffects.find(callee);
      if (effects == plan.directMethodEffects.end()) {
        depth = 0;
        break;
      }
      depth = std::max(depth, effects->second.depth + 1);
      entries = Budget::add(entries, Budget::multiply(calls, callableEntries[callee]));
    }
    // The structured body analysis already counted controls at every reached
    // iteration and in every invocation. Add one check per callable entry.
    // Use the same source transaction call depth as the staged ownership proof.
    if (depth && depth <= 128) {
      callableEntries[index] = entries;
      plan.directMethodEffects.try_emplace(
          index, StructuredMethodEffects{uses.expandedWork,
                                         Budget::add(entries, uses.sampledControls),
                                         depth, requiresSampling, uses.states,
                                         uses.writes, uses.formalWrites, uses.hasGuard});
    }
  }
  return success();
}

LogicalResult ClockedAnalyzer::resolveBranchWrites() {
  // A local Method shares the selected arm's candidate, including writes
  // made by other Methods it calls.
  for (auto [call, callee] : plan.methodCalls) {
    const auto &writes = methodUses[callee].writes;
    if (writes.empty())
      continue;
    for (auto branch = call->getParentOfType<IfOp>(); branch;
         branch = branch->getParentOfType<IfOp>()) {
      if (failed(budget.debit(writes.size(), branch)))
        return failure();
      plan.branchWrites[branch].append(writes);
    }
  }
  // Method-bearing arms are checked. Their sampled intents are selected by
  // lowering and their behavioral candidates already track whether they wrote.
  for (auto &[branch, writes] : plan.branchWrites) {
    llvm::sort(writes);
    writes.erase(std::unique(writes.begin(), writes.end()), writes.end());
  }
  return success();
}

LogicalResult ClockedAnalyzer::resolveRuleEffects(
    ArrayRef<StructuredChildState> childStates) {
  auto loopWritesState = [](Operation *op) {
    auto loop = dyn_cast<LoopOp>(op);
    return loop && !loop.getBody().front().getOps<WriteOp>().empty();
  };
  SmallVector<unsigned> writers(plan.variables.size(), 0);
  bool hasOrderedFifo = llvm::any_of(plan.fifos, [](const auto &fifo) {
    return fifo.producers.size() > 1 || fifo.consumers.size() > 1;
  });
  for (auto [index, body] : llvm::enumerate(ruleUses)) {
    auto &rule = plan.rules[index];
    for (auto [callee, calls] : body.methods)
      if (failed(mergeUses(body, methodUses[callee], rule.operation, calls)))
        return failure();
    if (failed(mergeUses(body, BodyUses{}, rule.operation)))
      return failure();
    if (failed(budget.debit(body.expandedWork, rule.operation)))
      return failure();
    for (unsigned state : body.writes)
      ++writers[state];
    rule.states = std::move(body.states);
    rule.writes = std::move(body.writes);
    rule.sampled = body.sampledControls != 0 || body.effects != 0 ||
        llvm::any_of(rule.childStates, [&](unsigned receiver) {
          return childStates[receiver].writer == index;
        });
    if (!rule.assertions.empty() || !rule.observations.empty()) {
      auto unsupported = rule.operation.walk([&](Operation *op) {
        bool resource = plan.fifoCalls.contains(op) || plan.transactionMemoryCalls.contains(op);
        if (isa<CallOp>(op) && !resource &&
            !plan.methodCalls.contains(op) && !plan.childMethodCalls.contains(op)) {
          op->emitOpError("effect Rule requires verified Methods or direct resources");
          return WalkResult::interrupt();
        }
        return WalkResult::advance();
      });
      if (unsupported.wasInterrupted())
        return failure();
      rule.sampled = true;
    }
  }
  for (auto &rule : plan.rules) {
    auto shared = [&](unsigned state) { return writers[state] > 1; };
    if (llvm::any_of(rule.writes, shared)) {
      // Every contributing Rule exposes its candidate and write domains.
      // The HWIR verifier independently checks the actual candidate wiring
      // and rejects overlapping grants.
      for (unsigned state : rule.writes)
        if (shared(state) && plan.boundVariables.contains(state))
          return rule.operation.emitOpError("shared state writer cannot bind a writable formal");
      auto unsupported = rule.operation.walk([&](Operation *op) {
        if (auto write = dyn_cast<WriteOp>(op)) {
          if (auto state = plan.stateAccesses.find(write);
              state != plan.stateAccesses.end() && shared(state->second) &&
              write->getParentOfType<LoopOp>()) {
            write.emitOpError("shared state requires directly sampled writes outside loops");
            return WalkResult::interrupt();
          }
        } else if (!hierarchy && isa<CallOp>(op) && !plan.fifoCalls.contains(op) &&
                   !plan.transactionMemoryCalls.contains(op)) {
          op->emitOpError("shared state writer requires explicit writes in the Rule");
          return WalkResult::interrupt();
        }
        return WalkResult::advance();
      });
      if (unsupported.wasInterrupted())
        return failure();
      rule.sampled = true;
    }
    if (!rule.requirements.empty() && (rule.sampled || !rule.resultUses.empty())) {
      rule.sampled = true;
      hasOrderedFifo = true;
    }
  }
  if (hasOrderedFifo) {
    // The HWIR Queue wiring inventory covers every local transactional driver.
    // Keep each direction in this Module under the checked proposal contract.
    for (auto &fifo : plan.fifos) {
      // An unbound downstream direction receives the root's default-zero
      // incoming route plus other Rules' admitted pops. The current Rule
      // can count only earlier actual pop paths in its own ordered body.
      // Only the legacy closed package has local incoming-credit wiring.
      // A hierarchy package retains the policy and actual accesses instead.
      fifo.localPopCredit = !hierarchy && !fifo.producers.empty() &&
                            fifo.downstreamPop && !fifo.rawOutput;
      for (unsigned producer : fifo.producers)
        plan.rules[producer].sampled = true;
      for (unsigned consumer : fifo.consumers)
        plan.rules[consumer].sampled = true;
    }
  }
  for (auto [index, rule] : llvm::enumerate(plan.rules)) {
    if (!rule.sampled)
      continue;
    // The hierarchy analysis checks actual Method effects after binding.
    // This restriction applies to the legacy local proposal wiring only.
    if (hierarchy || rule.requirements.empty())
      continue;
    auto invalid = rule.operation.walk([&](Operation *op) {
      auto localMethod = plan.methodCalls.find(op);
      // Read-only Methods may contribute ordered guards without changing the
      // FIFO demand or proposing writes outside the Rule's resource inventory.
      bool readOnlyMethod = localMethod != plan.methodCalls.end() &&
          methodUses[localMethod->second].writes.empty() &&
          methodUses[localMethod->second].formalWrites.empty() &&
          methodUses[localMethod->second].effects == 0;
      if (loopWritesState(op) ||
          (isa<CallOp>(op) && !plan.fifoCalls.contains(op) &&
           !plan.transactionMemoryCalls.contains(op) && !readOnlyMethod &&
           !(hierarchy && plan.childMethodCalls.contains(op)))) {
        op->emitOpError("ordered FIFO admission requires direct resource effects or read-only Methods");
        return WalkResult::interrupt();
      }
      return WalkResult::advance();
    });
    if (invalid.wasInterrupted())
      return failure();
  }
  return success();
}

} // namespace

namespace {

// True when reference formal `formal` of `module` accepts the module that
// declares it. A call through it reaches this definition's own Methods,
// which its own plan describes; no other definition is read.
bool acceptsCaller(ModuleOp module, unsigned formal) {
  auto rows = module.getRefFormalsAttr();
  return rows && cast<DictionaryAttr>(rows[formal])
                        .getAs<FlatSymbolRefAttr>("target")
                        .getValue() == module.getSymName();
}

} // namespace

LogicalResult buildClockedChecks(ModuleOp module, StructuredClocked &plan,
                                 ArrayRef<StructuredDefinition> definitions,
                                 ac::detail::SourceCheckBudget &budget) {
  bool hasSampledRules =
      llvm::any_of(plan.rules, [](const StructuredRule &rule) { return rule.sampled; });
  if (!hasSampledRules && plan.directMethodEffects.empty())
    return success();
  using Budget = ac::detail::SourceCheckBudget;
  Builder builder(module.getContext());
  auto symbol = FlatSymbolRefAttr::get(module.getSymNameAttr());
  auto sitePath = module.getSourceOwner().getAs<StringAttr>("path");
  auto field = builder.getDictionaryAttr({
      builder.getNamedAttr("kind", builder.getStringAttr("field")),
      builder.getNamedAttr("name", builder.getStringAttr("ordered"))});
  auto empty = builder.getArrayAttr({});
  auto indexed = module.walk([&](Operation *op) {
    if (failed(budget.debit(1, op)))
      return WalkResult::interrupt();
    auto index = builder.getDictionaryAttr({
        builder.getNamedAttr("kind", builder.getStringAttr("index")),
        builder.getNamedAttr("value", builder.getI64IntegerAttr(plan.orderedOccurrences.size()))});
    auto site = builder.getDictionaryAttr({
        builder.getNamedAttr("definition", symbol),
        builder.getNamedAttr("ast_path", builder.getArrayAttr({field, index}))});
    plan.orderedOccurrences.try_emplace(op, builder.getDictionaryAttr({
        builder.getNamedAttr("site", site), builder.getNamedAttr("expansion", empty)}));
    return WalkResult::advance();
  });
  if (indexed.wasInterrupted())
    return failure();
  if (!hasSampledRules)
    return success();

  SmallVector<uint64_t> methodSizes(plan.methods.size());
  struct ActiveIteration {
    const StructuredClocked *owner;
    LoopOp loop;
    uint64_t ordinal;
  };
  SmallVector<ActiveIteration> activeIterations;
  SmallVector<Operation *, 2> activeCalls;
  auto visit = [&](auto &&recurse, Block &body, const StructuredClocked &owner,
                   bool bound, auto &&onCheck, auto &&onCall,
                   auto &&onBoundCall, auto &&onEffect) -> void {
    for (Operation &op : body) {
      auto check = [&] { onCheck(owner, &op); };
      if (auto uses = owner.dataCaptureUses.find(&op);
          uses != owner.dataCaptureUses.end() &&
          !owner.transactionMemoryCalls.contains(&op))
        for (const auto &use : uses->second)
          if (use.calls == activeCalls &&
              std::equal(use.iterations.begin(), use.iterations.end(),
                         activeIterations.begin(), activeIterations.end(),
                         [](auto recorded, ActiveIteration current) {
                           return recorded.first == current.loop.getOperation() &&
                                  recorded.second == current.ordinal;
                         }))
            check();
      if (owner.guardedCaptureUses.contains(&op))
        check();
      if (isa<GuardOp>(op) || owner.checkedBranches.contains(&op))
        check();
      if (auto step = dyn_cast<StepOp>(op); step && step.getBreakIf())
        check();
      if (owner.fifoCalls.contains(&op))
        check();
      if (auto memory = owner.transactionMemoryCalls.find(&op);
          memory != owner.transactionMemoryCalls.end())
        for (unsigned i = 0, count = std::max<unsigned>(1, op.getNumOperands()); i < count; ++i)
          check();
      if (auto child = owner.childMethodCalls.find(&op);
          child != owner.childMethodCalls.end()) {
        const auto &binding = child->second;
        const auto &callee =
            (!binding.formal && binding.path.empty()) ||
                    (binding.formal && acceptsCaller(
                        op.getParentOfType<ModuleOp>(), *binding.formal))
                ? owner
                : *definitions[binding.definition].clocked;
        onBoundCall(owner, &op, callee, binding.method,
                    ArrayRef<InstanceOp>(binding.path));
      } else if (auto method = owner.methodCalls.find(&op); method != owner.methodCalls.end()) {
        if (bound)
          onBoundCall(owner, &op, owner, method->second, ArrayRef<InstanceOp>{});
        else
          onCall(&op, method->second);
      }
      if (auto effect = dyn_cast<EffectOp>(op))
        onEffect(owner, effect);
      if (auto branch = dyn_cast<IfOp>(op)) {
        recurse(recurse, branch.getThenBody().front(), owner, bound,
                onCheck, onCall, onBoundCall, onEffect);
        recurse(recurse, branch.getElseBody().front(), owner, bound,
                onCheck, onCall, onBoundCall, onEffect);
      } else if (auto loop = dyn_cast<LoopOp>(op)) {
        for (uint64_t i = 0, count = loop.getTripCountAttr().getInt(); i < count; ++i) {
          activeIterations.push_back({&owner, loop, i});
          recurse(recurse, loop.getBody().front(), owner, bound,
                  onCheck, onCall, onBoundCall, onEffect);
          activeIterations.pop_back();
        }
      }
    }
  };
  auto assignOffsets = [&](Block &body) {
    uint64_t next = 1;
    visit(visit, body, plan, false, [&](const StructuredClocked &, Operation *op) {
            if (plan.guardedCaptureUses.contains(op))
              plan.checkOffsets[op] = next;
            else
              plan.checkOffsets.try_emplace(op, next);
            next = Budget::add(next, 1);
          },
          [&](Operation *call, unsigned method) {
            plan.checkOffsets.try_emplace(call, next);
            next = Budget::add(next, methodSizes[method]);
          },
          [&](const StructuredClocked &, Operation *, const StructuredClocked &owner,
              unsigned method, ArrayRef<InstanceOp>) {
            next = Budget::add(next, owner.directMethodEffects.find(method)->second.boundChecks);
          }, [](const StructuredClocked &, EffectOp) {});
    return next;
  };
  for (unsigned method : plan.methodOrder)
    methodSizes[method] = assignOffsets(plan.methods[method].getBody().front());
  auto location = [&](Operation *op) {
    if (auto effect = dyn_cast<EffectOp>(op); effect && effect.getSourceSiteAttr()) {
      auto package = effect->getParentOfType<mlir::ModuleOp>();
      auto source = ac::detail::lookupAuthoredSiteLocation(
          package->getAttrOfType<ArrayAttr>(ac::detail::sourceSitesAttr),
          effect.getSourceSiteAttr(), effect.getKind() == "assert" ? "ac.expect" : "ac.observe");
      if (auto span = ac::detail::authoredSiteSpan(source))
        return span;
    }
    auto module = op->getParentOfType<ModuleOp>();
    auto ownerPath = module.getSourceOwner().getAs<StringAttr>("path");
    if (auto reference = op->getAttrOfType<DenseI32ArrayAttr>("ac.control_site")) {
      auto package = module->getParentOfType<mlir::ModuleOp>();
      auto source = ac::detail::lookupAuthoredSiteLocation(
          package->getAttrOfType<ArrayAttr>(ac::detail::sourceSitesAttr),
          reference, "ac.control");
      if (auto span = ac::detail::authoredSiteSpan(source);
          span && span.getAs<StringAttr>("path") == ownerPath)
        return span;
    }
    auto loc = dyn_cast<FileLineColLoc>(op->getLoc());
    uint64_t line = loc ? std::max<uint64_t>(loc.getLine(), 1) : 1;
    uint64_t col = loc ? std::max<uint64_t>(loc.getColumn(), 1) : 1;
    return builder.getDictionaryAttr({
        builder.getNamedAttr("path",
            ownerPath),
        builder.getNamedAttr("line", builder.getI64IntegerAttr(line)),
        builder.getNamedAttr("column", builder.getI64IntegerAttr(col)),
        builder.getNamedAttr("end_line", builder.getI64IntegerAttr(line)),
        builder.getNamedAttr("end_column", builder.getI64IntegerAttr(col + 1))});
  };
  llvm::DenseMap<ArrayAttr, llvm::StringSet<>> reportNames;
  uint64_t firstSlot = 0;
  for (auto &rule : plan.rules) {
    if (!rule.sampled)
      continue;
    auto registration = plan.orderedOccurrences.lookup(rule.operation);
    auto &body = rule.operation.getBody().front();
    auto count = assignOffsets(body);
    count = Budget::add(count, rule.assertions.size());
    if (failed(budget.debit(count, rule.operation)))
      return failure();
    rule.checks.reserve(count);
    auto expandedOccurrence = [&](const StructuredClocked &owner, Operation *op) {
      auto occurrence = owner.orderedOccurrences.lookup(op);
      if (!activeIterations.empty()) {
        auto originalExpansion = occurrence.getAs<ArrayAttr>("expansion");
        SmallVector<Attribute> expansion(originalExpansion.begin(), originalExpansion.end());
        for (auto [iterationOwner, loop, ordinal] : activeIterations)
          expansion.push_back(builder.getDictionaryAttr({
            builder.getNamedAttr("kind", builder.getStringAttr("iteration")),
            builder.getNamedAttr("site", iterationOwner->orderedOccurrences.lookup(loop).get("site")),
            builder.getNamedAttr("ordinal", builder.getI64IntegerAttr(ordinal)),
            builder.getNamedAttr("value", builder.getDictionaryAttr({
                builder.getNamedAttr("kind", builder.getStringAttr("integer")),
                builder.getNamedAttr("value", ac::MathIntAttr::get(
                    builder.getContext(), llvm::APSInt::getUnsigned(ordinal)))}))}));
        occurrence = builder.getDictionaryAttr({
            builder.getNamedAttr("site", occurrence.get("site")),
            builder.getNamedAttr("expansion", builder.getArrayAttr(expansion))});
      }
      return occurrence;
    };
    auto addCheck = [&](Operation *op, DictionaryAttr occurrence,
                        DictionaryAttr callSite = {}) {
      auto id = builder.getDictionaryAttr({
          builder.getNamedAttr("registration", registration),
          builder.getNamedAttr("check", occurrence),
          builder.getNamedAttr("obligation", builder.getI64IntegerAttr(rule.checks.size()))});
      rule.checks.push_back({id, location(op), op, callSite});
    };
    auto add = [&](const StructuredClocked &owner, Operation *op) {
      addCheck(op, expandedOccurrence(owner, op));
    };
    rule.assertions.clear();
    rule.observations.clear();
    SmallVector<DictionaryAttr> assertionOccurrences;
    ArrayAttr logicalReceiver = empty;
    LogicalResult effectStatus = success();
    auto rememberEffect = [&](const StructuredClocked &owner, EffectOp effect) {
      if (failed(effectStatus))
        return;
      uint64_t slots = std::max<std::size_t>(1, effect.getValues().size());
      if (failed(budget.debit(1 + slots + activeIterations.size(), effect))) {
        effectStatus = failure();
        return;
      }
      auto occurrence = expandedOccurrence(owner, effect);
      if (effect.getKind() == "assert") {
        rule.assertions.push_back(effect);
        assertionOccurrences.push_back(occurrence);
        return;
      }
      auto flattenedOwner = effect.getLogicalOwnerAttr();
      if (effect.getKind() == "report") {
        auto name = effect.getSpecAttr().getAs<StringAttr>("name").getValue();
        auto reportOwner = flattenedOwner ? flattenedOwner : logicalReceiver;
        if (!reportNames[reportOwner].insert(name).second) {
          effectStatus = effect.emitOpError("report name must be unique within logical owner: ")
                         << name;
          return;
        }
      }
      if (slots > std::numeric_limits<unsigned>::max() - firstSlot) {
        effectStatus = effect.emitOpError("observation slot inventory exceeds Runtime capacity");
        return;
      }
      NamedAttrList identity({
          builder.getNamedAttr("registration", registration),
          builder.getNamedAttr("site", occurrence),
          builder.getNamedAttr("ordinal", builder.getI64IntegerAttr(rule.observations.size())),
          builder.getNamedAttr("invocation", empty),
          builder.getNamedAttr("owner", builder.getDictionaryAttr({
              builder.getNamedAttr("instance_path", empty)}))});
      if (flattenedOwner)
        identity.append("flattened_owner", flattenedOwner);
      rule.observations.push_back(
          {effect, identity.getDictionary(builder.getContext()), location(effect),
           static_cast<unsigned>(firstSlot)});
      firstSlot += slots;
    };
    add(plan, rule.operation);
    auto expand = [&](auto &&self, const StructuredClocked &owner, unsigned method,
                      bool bound, ArrayRef<InstanceOp> path, Operation *call,
                      DictionaryAttr callSite) -> void {
      ArrayAttr prior = logicalReceiver;
      if (!path.empty()) {
        SmallVector<Attribute> instances;
        for (auto instance : path)
          instances.push_back(instance.getSymNameAttr());
        logicalReceiver = builder.getArrayAttr(instances);
      }
      if (!bound)
        activeCalls.push_back(call);
      auto restore = llvm::scope_exit([&] {
        logicalReceiver = prior;
        if (!bound)
          activeCalls.pop_back();
      });
      auto definition = owner.methods[method];
      addCheck(definition, expandedOccurrence(owner, definition), callSite);
      visit(visit, definition.getBody().front(), owner, bound, add,
            [&](Operation *nested, unsigned next) {
              self(self, owner, next, false, {}, nested,
                   expandedOccurrence(owner, nested));
            },
            [&](const StructuredClocked &caller, Operation *site,
                const StructuredClocked &callee, unsigned next, ArrayRef<InstanceOp> path) {
              self(self, callee, next, true, path, nullptr,
                   expandedOccurrence(caller, site));
            },
            rememberEffect);
    };
    visit(visit, body, plan, false, add,
          [&](Operation *call, unsigned method) {
            expand(expand, plan, method, false, {}, call,
                   expandedOccurrence(plan, call));
          },
          [&](const StructuredClocked &caller, Operation *site,
              const StructuredClocked &callee, unsigned method, ArrayRef<InstanceOp> path) {
            expand(expand, callee, method, true, path, nullptr,
                   expandedOccurrence(caller, site));
          },
          rememberEffect);
    if (failed(effectStatus))
      return failure();
    for (auto [assertion, occurrence] :
         llvm::zip_equal(rule.assertions, assertionOccurrences)) {
      plan.checkOffsets.try_emplace(assertion, rule.checks.size());
      addCheck(assertion, occurrence);
    }
  }
  return success();
}

namespace {

FailureOr<StructuredClocked> ClockedAnalyzer::run(ClockedCallBinder bindCalls) {
  if (failed(collect()))
    return failure();
  methodUses.resize(plan.methods.size());
  ruleUses.resize(plan.rules.size());
  for (Operation &op : module.getBody().front()) {
    if (auto call = dyn_cast<CallOp>(op); call && call.getInterfaceAttr()) {
      auto receiver = call.getReceiverAttr();
      auto memory = receiver ? memories.find(receiver.getRootReference().getValue()) : memories.end();
      if (memory != memories.end()) {
        if (failed(bindRawMemory(call, memory->second)))
          return failure();
      } else if (failed(verifyAttributes(call, {"receiver", "interface"})) ||
                 failed(bindFifo(call, std::nullopt))) {
        return failure();
      }
    } else if (auto read = dyn_cast<ReadOp>(op)) {
      if (failed(bindState(read, read.getStateAttr(), read.getValue(), {}, nullptr, false)))
        return failure();
    }
  }
  for (const auto &memory : plan.memories)
    if (!memory.transactional && !memory.raw)
      return memory.instance->emitOpError("raw Memory instance requires a graph binding");
  for (auto [index, method] : llvm::enumerate(plan.methods)) {
    for (Type type : method.getFunctionType().getResults())
      if (failed(verifyValueType(hardware, type, method)))
        return failure();
    if (failed(verifyBody(method, method.getBody().front(), methodUses[index], std::nullopt)))
      return failure();
  }
  if (failed(resolveMethodEffects()))
    return failure();
  auto childStates = bindCalls(plan);
  if (failed(childStates))
    return failure();
  for (auto [index, rule] : llvm::enumerate(plan.rules)) {
    auto operation = rule.operation;
    for (Type type : operation.getFunctionType().getResults())
      if (failed(verifyValueType(hardware, type, operation)))
        return failure();
    if (failed(verifyBody(operation, operation.getBody().front(),
                          ruleUses[index], unsigned(index))))
      return failure();
  }
  if (failed(resolveBranchWrites()) || failed(resolveRuleEffects(*childStates)))
    return failure();
  return std::move(plan);
}

} // namespace

bool hasGeneratedDomain(RootOp root) {
  auto domains = root->getAttrOfType<ArrayAttr>("domains");
  if (!domains || domains.size() != 1)
    return false;
  auto domain = dyn_cast<DictionaryAttr>(domains[0]);
  if (!domain || domain.size() != 4)
    return false;
  auto equals = [](DictionaryAttr attrs, StringRef key, StringRef expected) {
    auto value = attrs.getAs<StringAttr>(key);
    return value && value.getValue() == expected;
  };
  auto generated = [&](StringRef key, StringRef expected) {
    auto source = domain.getAs<DictionaryAttr>(key);
    return source && source.size() == 1 && equals(source, "generated", expected);
  };
  return equals(domain, "name", "default") && equals(domain, "edge", "rising") &&
         generated("clock", "pyc_clk") && generated("reset", "pyc_rst");
}

LogicalResult verifyFifoPrimitive(PrimitiveOp primitive,
                                   const ac::HardwareAnalysis &hardware) {
  if (failed(verifyAttributes(primitive, {"sym_name", "native_kind", "version",
                                         "element", "depth", "latency", "ready_policy",
                                         "ac.payload_constraint"})))
    return failure();
  if (primitive.getNativeKind() != "fifo" || primitive.getVersion() != 1)
    return primitive.emitOpError("clocked GFIR supports native FIFO version 1");
  auto element = primitive->getAttrOfType<TypeAttr>("element");
  auto policy = primitive->getAttrOfType<StringAttr>("ready_policy");
  auto positive = [&](StringRef key) {
    return ac::detail::isPositiveQueueSize(primitive->getAttrOfType<IntegerAttr>(key));
  };
  if (!element || !positive("depth") || !positive("latency") || !policy ||
      (policy.getValue() != "local_occupancy" && policy.getValue() != "downstream_pop"))
    return primitive.emitOpError("FIFO requires element, positive u64 depth/latency and ready_policy");
  if (failed(verifyValueType(hardware, element.getValue(), primitive,
                             /*maxTableRank=*/1)))
    return failure();
  return verifyPayloadConstraint(primitive, element.getValue(), hardware);
}

FailureOr<StructuredMemory>
describeRawMemory(PrimitiveOp primitive, const ac::HardwareAnalysis &hardware) {
  if (failed(verifyAttributes(primitive, {"sym_name", "native_kind", "version",
                                         "element", "kind", "depth", "access",
                                         "ac.payload_constraint"})))
    return failure();
  auto kind = primitive->getAttrOfType<StringAttr>("kind");
  auto element = primitive->getAttrOfType<TypeAttr>("element");
  auto access = primitive->getAttrOfType<StringAttr>("access");
  auto depth = primitive->getAttrOfType<IntegerAttr>("depth");
  if (primitive.getVersion() != 1 || !kind ||
      (kind.getValue() != "sync_mem" && kind.getValue() != "sync_mem_dp" &&
       kind.getValue() != "byte_mem") ||
      !access || (access.getValue() != "raw" && access.getValue() != "transaction") || !element ||
      !depth || !depth.getType().isSignlessInteger(64) || depth.getInt() <= 0)
    return primitive.emitOpError("expected Memory v1 with access, kind, element and positive i64 depth");
  auto type = element.getValue();
  bool transactional = access.getValue() == "transaction";
  if (failed(verifyValueType(hardware, type, primitive)) ||
      failed(verifyPayloadConstraint(primitive, type, hardware)))
    return failure();
  auto width = hardware.getPackedWidth(type, {}, primitive);
  if (failed(width))
    return failure();
  if (*width == 0 || *width > std::numeric_limits<unsigned>::max() ||
      (kind.getValue() == "byte_mem" && *width % 8 != 0))
    return primitive.emitOpError("Memory payload has an unsupported packed width");
  uint64_t size = depth.getValue().getZExtValue();
  return StructuredMemory{InstanceOp{}, type, kind.getValue(), size,
                          std::max(1u, llvm::Log2_64_Ceil(size)),
                          unsigned(*width / 8 + (*width % 8 != 0)), CallOp{}, transactional};
}

FailureOr<StructuredClocked>
analyzeClocked(ModuleOp module, const ac::HardwareAnalysis &hardware,
               ac::detail::SourceCheckBudget &budget,
               NestedCallBinder bindNested, ClockedCallBinder bindCalls) {
  return ClockedAnalyzer(module, hardware, budget, bindNested).run(bindCalls);
}

} // namespace acir::gfir::detail
