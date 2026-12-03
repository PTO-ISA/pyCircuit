#include "pycircuit/Dialect/GFIR/GFIROps.h"
#include "pycircuit/Dialect/GFIR/GFIRDialect.h"
#include "Dialect/ACIR/ACIRSourceContracts.h"
#include "pycircuit/Interfaces/ModuleChildInterfaces.h"
#include "pycircuit/Dialect/ACIR/SourceEffects.h"
#include "IR/StateDeclarationContracts.h"
#include "mlir/IR/BuiltinOps.h"
#include "mlir/Dialect/Func/IR/FuncOps.h"
#include "mlir/IR/OpImplementation.h"
#include "mlir/IR/SymbolTable.h"
#include "llvm/ADT/DenseSet.h"
#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/StringSet.h"
#include <memory>

using namespace mlir;

namespace acir::gfir {

// GFIR owns concrete state local verification (B1-boundary.md). These native
// verifiers prove local structure, placement and literal-shape facts only.
// The staged package pipeline's bound checks (resolved control widths,
// constraint semantics, initializer closure, pairing inventory) remain
// separate obligations; parsing or mlir::verify alone never authorizes
// publication, refinement or execution.

void StateOp::getEffects(
    llvm::SmallVectorImpl<MemoryEffects::EffectInstance> &effects) {
  // Same storage resource identity as the source declaration it replaces.
  effects.emplace_back(MemoryEffects::Allocate::get(),
                       ac::SourceStateResource::get());
  effects.emplace_back(MemoryEffects::Read::get(),
                       ac::SourceStateResource::get());
}

LogicalResult StateOp::verify() {
  if (failed(ac::verifyRoutedLogicalStatePlacement(getOperation())))
    return failure();
  if ((*this)->hasAttr("sym_name"))
    return emitOpError() << "state uses instance_name; sym_name is unsupported";
  if (failed(ac::verifyNamedLogicalDeclaration(getOperation(),
                                                 getInstanceNameAttr())))
    return failure();
  auto owner = (*this)->getParentOp();
  for (Operation &other : owner->getRegion(0).front())
    if (&other != getOperation() &&
        (isa<ModuleChildOpInterface, LogicalStateOpInterface>(other)) &&
        other.getAttrOfType<StringAttr>("instance_name") ==
            getInstanceNameAttr())
      return emitOpError() << "state instance_name must be unique across state "
                              "and child instance declarations";
  for (Operation &other : owner->getRegion(0).front()) {
    if (&other == getOperation())
      continue;
    auto peer = dyn_cast<LogicalStateOpInterface>(other);
    if (!peer)
      continue;
    if (ac::detail::compareClosedSourceStructure(
            getOccurrence(), peer.getStateOccurrence()) == 0)
      return emitOpError() << "state declarations require distinct occurrence "
                              "identities within their module";
  }
  if (failed(ac::verifyLiteralControlWidth(getOperation(), getClk(),
                                             "state clock")) ||
      (getRst() && failed(ac::verifyLiteralControlWidth(getOperation(), getRst(),
                                             "state reset"))))
    return failure();
  if (getInitial() && !ac::areEquivalentHardwareTypes(getInitial().getType(), getQ().getType()))
    return emitOpError()
           << "initial value and old-Q payload types must match";
  if (getResetValue() && !ac::areEquivalentHardwareTypes(getResetValue().getType(), getQ().getType()))
    return emitOpError("reset value must match the state payload type");
  // Test the raw attribute so a present-but-malformed constraint is still
  // rejected downstream; the interface getter alone would silently skip a
  // non-Dictionary attribute. The semantic SymbolicFixedBits and scope
  // checks stay with the bound stage verifier.
  if (Attribute constraint = (*this)->getAttr("ac.payload_constraint"))
    if (failed(ac::verifyPayloadConstraintShape(getOperation(), constraint,
                                                  getQ().getType())))
      return failure();
  // Local same-block pairing: exactly one update binds this Q, deduplicating
  // a Q that also appears as the update's candidate. The package declaration
  // binding independently re-establishes the complete inventory.
  LogicalStateUpdateOpInterface paired;
  for (Operation *user : getQ().getUsers()) {
    auto update = dyn_cast<LogicalStateUpdateOpInterface>(user);
    if (!update || update->getBlock() != (*this)->getBlock() ||
        update->getNumOperands() != 3 ||
        update.getUpdatedStateQ() != getQ())
      continue;
    if (paired && paired != update)
      return emitOpError()
             << "routed logical state requires exactly one same-block update";
    paired = update;
  }
  if (!paired)
    return emitOpError()
           << "routed logical state requires exactly one same-block update";
  return success();
}

void StateUpdateOp::getEffects(
    llvm::SmallVectorImpl<MemoryEffects::EffectInstance> &effects) {
  effects.emplace_back(MemoryEffects::Write::get(),
                       ac::SourceStateResource::get());
}

LogicalResult StateUpdateOp::verify() {
  if (failed(ac::verifyRoutedLogicalStatePlacement(getOperation())))
    return failure();
  if (!(*this)->getAttrs().empty())
    return emitOpError() << "state update does not accept attributes";
  // The bound Q must be the direct result of one same-block gfir.state;
  // a source ac.state never satisfies this routed pairing.
  auto state = getState().getDefiningOp<StateOp>();
  if (!state || state->getBlock() != (*this)->getBlock())
    return emitOpError()
           << "state must be the direct result of a same-module gfir.state";
  if (failed(verifyLogicalStateStructure(state.getOperation())))
    return failure();
  if (!ac::areEquivalentHardwareTypes(getState().getType(),
                                      getCandidate().getType()))
    return emitOpError() << "candidate must exactly match the state payload type";
  return ac::verifyLiteralControlWidth(getOperation(), getIntent(),
                                         "state update intent");
}

// ---------------------------------------------------------------------------
// Structured package operations. Local checks only: types, region shapes,
// names and placement. Symbol resolution across the package closure, acyclic
// call graphs and the static evaluation order are package-level obligations
// of the structured analysis and stay out of these verifiers.
// ---------------------------------------------------------------------------

RuleOp findRule(ModuleOp module, FlatSymbolRefAttr name) {
  for (auto rule : module.getBody().front().getOps<RuleOp>())
    if (rule.getSymName() == name.getValue())
      return rule;
  return {};
}

MethodOp findMethod(ModuleOp module, StringAttr name) {
  for (auto method : module.getBody().front().getOps<MethodOp>())
    if (method.getSymName() == name.getValue())
      return method;
  return {};
}

namespace {

bool isOrderedOwner(Operation *op) {
  return isa<RuleOp, MethodOp, IfOp, LoopOp, SwitchOp>(op);
}

bool isValueOwner(Operation *op) {
  return isa<ModuleOp>(op) || isOrderedOwner(op);
}

// The rule or method whose ordered body (possibly nested through control
// regions) contains this statement, or null.
Operation *orderedStatementOwner(Operation *op) {
  Operation *owner = op->getParentOp();
  while (isa_and_nonnull<IfOp, LoopOp, SwitchOp>(owner))
    owner = owner->getParentOp();
  return isa_and_nonnull<RuleOp, MethodOp>(owner) ? owner : nullptr;
}

LogicalResult verifyOrderedTerminator(Operation *op, Region &body) {
  if (body.front().empty() || !isa<YieldOp>(body.front().back()))
    return op->emitOpError("ordered body must end with gfir.yield");
  return success();
}

LogicalResult verifyModuleDeclaration(Operation *op) {
  if (!isa<ModuleOp>(op->getParentOp()))
    return op->emitOpError("requires direct gfir.module placement");
  return success();
}

// Resource declaration names are unique within their module graph.
LogicalResult verifyUniqueDeclaration(Operation *op) {
  auto name = op->getAttrOfType<StringAttr>("sym_name");
  for (Operation &other : *op->getBlock()) {
    if (&other == op)
      continue;
    if (other.getAttrOfType<StringAttr>("sym_name") == name)
      return op->emitOpError() << "declaration name '" << name.getValue()
                               << "' must be unique within the module";
  }
  return success();
}

ParseResult parseTypedOperandList(
    OpAsmParser &parser, SmallVectorImpl<OpAsmParser::UnresolvedOperand> &operands,
    SmallVectorImpl<Type> &types) {
  return parser.parseCommaSeparatedList(
      OpAsmParser::Delimiter::Paren,
      [&]() -> ParseResult {
        OpAsmParser::UnresolvedOperand operand;
        Type type;
        if (parser.parseOperand(operand) || parser.parseColonType(type))
          return failure();
        operands.push_back(operand);
        types.push_back(type);
        return success();
      });
}

// Shared bracket projection: string brackets name struct fields, SSA brackets
// carry dynamic table indices with their types.
ParseResult parseProjection(OpAsmParser &parser, SmallVectorImpl<Attribute> &fields,
                            SmallVectorImpl<OpAsmParser::UnresolvedOperand> &indices,
                            SmallVectorImpl<Type> &indexTypes) {
  while (succeeded(parser.parseOptionalLSquare())) {
    std::string field;
    if (succeeded(parser.parseOptionalString(&field))) {
      if (field.empty())
        return parser.emitError(parser.getCurrentLocation(),
                                "field name must be nonempty");
      if (parser.parseRSquare())
        return failure();
      fields.push_back(parser.getBuilder().getStringAttr(field));
      continue;
    }
    OpAsmParser::UnresolvedOperand index;
    Type type;
    if (parser.parseOperand(index) || parser.parseColonType(type) ||
        parser.parseRSquare())
      return failure();
    indices.push_back(index);
    indexTypes.push_back(type);
  }
  return success();
}

void printProjection(OpAsmPrinter &printer, ArrayAttr fields, ValueRange indices) {
  if (fields)
    for (Attribute field : fields) {
      printer << '[';
      printer.printAttributeWithoutType(field);
      printer << ']';
    }
  for (Value index : indices) {
    printer << '[' << index << " : " << index.getType() << ']';
  }
}

// Parses one `%name = %capture : type` binding inside a caller-provided
// delimiter.
ParseResult parseCaptureBinding(OpAsmParser &parser, OperationState &result,
                                SmallVectorImpl<OpAsmParser::Argument> &arguments) {
  OpAsmParser::Argument argument;
  OpAsmParser::UnresolvedOperand capture;
  if (parser.parseArgument(argument) || parser.parseEqual() ||
      parser.parseOperand(capture) || parser.parseColonType(argument.type) ||
      parser.resolveOperand(capture, argument.type, result.operands))
    return failure();
  arguments.push_back(argument);
  return success();
}

void printCaptureBinding(OpAsmPrinter &printer, BlockArgument argument,
                         Value capture) {
  printer.printOperand(argument);
  printer << " = ";
  printer.printOperand(capture);
  printer << " : " << argument.getType();
}

} // namespace

ParseResult ModuleOp::parse(OpAsmParser &parser, OperationState &result) {
  StringAttr name;
  SmallVector<OpAsmParser::Argument> arguments;
  SmallVector<Type> resultTypes;
  if (parser.parseSymbolName(name, "sym_name", result.attributes) ||
      parser.parseArgumentList(arguments, OpAsmParser::Delimiter::Paren,
                               /*allowType=*/true) ||
      parser.parseArrowTypeList(resultTypes) ||
      parser.parseOptionalAttrDictWithKeyword(result.attributes))
    return failure();
  SmallVector<Type> inputTypes;
  for (const auto &argument : arguments)
    inputTypes.push_back(argument.type);
  result.addAttribute("function_type",
                      TypeAttr::get(parser.getBuilder().getFunctionType(
                          inputTypes, resultTypes)));
  return parser.parseRegion(*result.addRegion(), arguments,
                            /*enableNameShadowing=*/true);
}

void ModuleOp::print(OpAsmPrinter &printer) {
  printer << ' ';
  printer.printSymbolName(getSymName());
  printer << '(';
  llvm::interleaveComma(getBody().front().getArguments(), printer,
                        [&](BlockArgument argument) {
                          printer.printRegionArgument(argument);
                        });
  printer << ") -> (";
  llvm::interleaveComma(getFunctionType().getResults(), printer,
                        [&](Type type) { printer.printType(type); });
  printer << ')';
  printer.printOptionalAttrDictWithKeyword(
      (*this)->getAttrs(), {"sym_name", "function_type"});
  printer << ' ';
  printer.printRegion(getBody(), /*printEntryBlockArgs=*/false,
                      /*printBlockTerminators=*/true);
}

LogicalResult ModuleOp::verify() {
  if (!isa<mlir::ModuleOp>((*this)->getParentOp()))
    return emitOpError("requires package placement");
  if (failed(ac::detail::verifySourceOwner(
          getSourceOwner(), [&] { return emitOpError(); })))
    return failure();
  FunctionType signature = getFunctionType();
  if (getInputNames().size() != signature.getNumInputs() ||
      getOutputNames().size() != signature.getNumResults())
    return emitOpError("port name counts must match the function signature");
  llvm::StringSet<> names;
  for (ArrayAttr list : {getInputNames(), getOutputNames()})
    for (Attribute raw : list) {
      StringRef name = cast<StringAttr>(raw).getValue();
      if (name == "pyc_clk" || name == "pyc_rst")
        return emitOpError("the physical clock and reset ports do not exist "
                           "on structured modules");
      if (name.empty() || name.contains('\0') || !names.insert(name).second)
        return emitOpError("port names must be nonempty and unique");
    }
  if (auto domains = getDomainsAttr()) {
    if (domains.empty())
      return emitOpError("domains must not be empty when present");
    if (domains.size() > 1)
      return emitOpError("structured v1 admits at most one clock domain");
  }
  if (!getBody().hasOneBlock())
    return emitOpError("requires one body block");
  if (!llvm::equal(getBody().front().getArgumentTypes(), signature.getInputs()))
    return emitOpError("body arguments must match the function inputs");
  return success();
}

LogicalResult ModuleOp::verifyRegions() {
  Block &body = getBody().front();
  if (body.empty() || !isa<YieldOp>(body.back()))
    return emitOpError("body must end with gfir.yield");
  return success();
}

ParseResult VarOp::parse(OpAsmParser &parser, OperationState &result) {
  StringAttr name;
  OpAsmParser::UnresolvedOperand initial;
  Type initialType;
  if (parser.parseSymbolName(name, "sym_name", result.attributes) ||
      parser.parseKeyword("init") || parser.parseOperand(initial) ||
      parser.parseOptionalAttrDict(result.attributes) ||
      parser.parseColonType(initialType) ||
      parser.resolveOperand(initial, initialType, result.operands))
    return failure();
  result.addTypes({ac::StateType::get(parser.getContext(), initialType)});
  return success();
}

void VarOp::print(OpAsmPrinter &printer) {
  printer << ' ';
  printer.printSymbolName(getSymName());
  printer << " init " << getInitial();
  printer.printOptionalAttrDict((*this)->getAttrs(), {"sym_name"});
  printer << " : " << getInitial().getType();
}

LogicalResult VarOp::verify() {
  if (failed(verifyModuleDeclaration(getOperation())))
    return failure();
  if (getHandle().getType() !=
      ac::StateType::get(getContext(), getInitial().getType()))
    return emitOpError("handle type must be !ac.state<type(initial)>");
  return verifyUniqueDeclaration(getOperation());
}

void VarOp::getEffects(
    llvm::SmallVectorImpl<MemoryEffects::EffectInstance> &effects) {
  effects.emplace_back(MemoryEffects::Allocate::get(),
                       ac::SourceStateResource::get());
  effects.emplace_back(MemoryEffects::Read::get(),
                       ac::SourceStateResource::get());
}

ParseResult QueueOp::parse(OpAsmParser &parser, OperationState &result) {
  StringAttr name;
  TypeAttr element;
  IntegerAttr depth, latency;
  StringAttr policy;
  auto &builder = parser.getBuilder();
  if (parser.parseSymbolName(name, "sym_name", result.attributes) ||
      parser.parseKeyword("element") ||
      parser.parseAttribute(element, "element", result.attributes) ||
      parser.parseKeyword("depth") ||
      parser.parseAttribute(depth, builder.getI64Type(), "depth",
                            result.attributes) ||
      parser.parseKeyword("latency") ||
      parser.parseAttribute(latency, builder.getI64Type(), "latency",
                            result.attributes) ||
      parser.parseKeyword("policy") ||
      parser.parseAttribute(policy, "policy", result.attributes) ||
      parser.parseOptionalAttrDict(result.attributes))
    return failure();
  SmallVector<OpAsmParser::UnresolvedOperand> in, out;
  SmallVector<Type> inTypes, outTypes;
  if (succeeded(parser.parseOptionalKeyword("in")) &&
      (parseTypedOperandList(parser, in, inTypes) || in.size() > 2))
    return failure();
  if (succeeded(parser.parseOptionalKeyword("out")) &&
      (parseTypedOperandList(parser, out, outTypes) || out.size() > 1))
    return failure();
  SmallVector<OpAsmParser::UnresolvedOperand> operands(in);
  SmallVector<Type> types(inTypes);
  operands.append(out.begin(), out.end());
  types.append(outTypes.begin(), outTypes.end());
  if (parser.resolveOperands(operands, types, parser.getCurrentLocation(),
                             result.operands))
    return failure();
  result.addAttribute("operandSegmentSizes",
                      builder.getDenseI32ArrayAttr(
                          {in.empty() ? 0 : 1, in.size() == 2 ? 1 : 0,
                           out.empty() ? 0 : 1}));
  result.addTypes({ac::QueueType::get(builder.getContext(), element.getValue())});
  return success();
}

void QueueOp::print(OpAsmPrinter &printer) {
  printer << ' ';
  printer.printSymbolName(getSymName());
  printer << " element ";
  printer.printAttributeWithoutType(getElementAttr());
  printer << " depth ";
  printer.printAttributeWithoutType(getDepthAttr());
  printer << " latency ";
  printer.printAttributeWithoutType(getLatencyAttr());
  printer << " policy ";
  printer.printAttributeWithoutType(getPolicyAttr());
  printer.printOptionalAttrDict(
      (*this)->getAttrs(),
      {"sym_name", "element", "depth", "latency", "policy",
       "operandSegmentSizes"});
  if (getInValid() || getInData()) {
    printer << " in(";
    llvm::SmallVector<Value, 2> ins;
    if (getInValid())
      ins.push_back(getInValid());
    if (getInData())
      ins.push_back(getInData());
    llvm::interleaveComma(ins, printer, [&](Value value) {
      printer.printOperand(value);
      printer << " : " << value.getType();
    });
    printer << ')';
  }
  if (getOutReady()) {
    printer << " out(";
    printer.printOperand(getOutReady());
    printer << " : " << getOutReady().getType();
    printer << ')';
  }
}

LogicalResult QueueOp::verify() {
  if (failed(verifyModuleDeclaration(getOperation())))
    return failure();
  if (getDepthAttr().getInt() < 1)
    return emitOpError("depth must be at least 1");
  StringRef policy = getPolicy();
  if (policy != "local_occupancy" && policy != "downstream_pop")
    return emitOpError("policy must be local_occupancy or downstream_pop");
  if (!getInValid() != !getInData())
    return emitOpError("in_valid and in_data must be bound together");
  if (getInData() && getInData().getType() != getElement())
    return emitOpError("in_data must have the queue element type");
  if (getHandle().getType() !=
      ac::QueueType::get(getContext(), getElement()))
    return emitOpError("handle type must be !ac.queue<element>");
  return verifyUniqueDeclaration(getOperation());
}

void QueueOp::getEffects(
    llvm::SmallVectorImpl<MemoryEffects::EffectInstance> &effects) {
  effects.emplace_back(MemoryEffects::Allocate::get());
}

ParseResult MemoryOp::parse(OpAsmParser &parser, OperationState &result) {
  StringAttr name, kind;
  TypeAttr element;
  IntegerAttr depth;
  auto &builder = parser.getBuilder();
  if (parser.parseSymbolName(name, "sym_name", result.attributes) ||
      parser.parseKeyword("element") ||
      parser.parseAttribute(element, "element", result.attributes) ||
      parser.parseKeyword("kind") ||
      parser.parseAttribute(kind, "kind", result.attributes) ||
      parser.parseKeyword("depth") ||
      parser.parseAttribute(depth, builder.getI64Type(), "depth",
                            result.attributes) ||
      parser.parseOptionalAttrDict(result.attributes))
    return failure();
  result.addTypes(
      {ac::PrimitiveType::get(builder.getContext(), element.getValue())});
  return success();
}

void MemoryOp::print(OpAsmPrinter &printer) {
  printer << ' ';
  printer.printSymbolName(getSymName());
  printer << " element ";
  printer.printAttributeWithoutType(getElementAttr());
  printer << " kind ";
  printer.printAttributeWithoutType(getKindAttr());
  printer << " depth ";
  printer.printAttributeWithoutType(getDepthAttr());
  printer.printOptionalAttrDict(
      (*this)->getAttrs(), {"sym_name", "element", "kind", "depth"});
}

LogicalResult MemoryOp::verify() {
  if (failed(verifyModuleDeclaration(getOperation())))
    return failure();
  StringRef kind = getKind();
  if (kind != "sync_mem" && kind != "sync_mem_dp" && kind != "byte_mem")
    return emitOpError("kind must be sync_mem, sync_mem_dp or byte_mem");
  if (getHandle().getType() !=
      ac::PrimitiveType::get(getContext(), getElement()))
    return emitOpError("handle type must be !ac.primitive<element>");
  return verifyUniqueDeclaration(getOperation());
}

void MemoryOp::getEffects(
    llvm::SmallVectorImpl<MemoryEffects::EffectInstance> &effects) {
  effects.emplace_back(MemoryEffects::Allocate::get());
}

ParseResult InstanceOp::parse(OpAsmParser &parser, OperationState &result) {
  StringAttr name;
  FlatSymbolRefAttr callee;
  if (parser.parseSymbolName(name, "sym_name", result.attributes) ||
      parser.parseKeyword("of") ||
      parser.parseAttribute(callee, "callee", result.attributes))
    return failure();
  SmallVector<OpAsmParser::UnresolvedOperand> params;
  SmallVector<Type> paramTypes;
  if (parseTypedOperandList(parser, params, paramTypes) ||
      parser.parseOptionalAttrDict(result.attributes) ||
      parser.resolveOperands(params, paramTypes, parser.getCurrentLocation(),
                             result.operands))
    return failure();
  result.addTypes({ac::ModuleRefType::get(parser.getContext(), callee)});
  return success();
}

void InstanceOp::print(OpAsmPrinter &printer) {
  printer << ' ';
  printer.printSymbolName(getSymName());
  printer << " of ";
  printer.printAttributeWithoutType(getCalleeAttr());
  printer << '(';
  llvm::interleaveComma(getParams(), printer, [&](Value value) {
    printer.printOperand(value);
    printer << " : " << value.getType();
  });
  printer << ')';
  printer.printOptionalAttrDict((*this)->getAttrs(), {"sym_name", "callee"});
}

LogicalResult InstanceOp::verify() {
  if (failed(verifyModuleDeclaration(getOperation())))
    return failure();
  if (llvm::any_of(getParams(), [](Value param) {
        return !isa<ac::ModuleRefType>(param.getType());
      }))
    return emitOpError("instance parameters must be module_ref handles");
  if (getHandle().getType() != ac::ModuleRefType::get(getContext(), getCalleeAttr()))
    return emitOpError("handle type must be !ac.module_ref<@callee>");
  return verifyUniqueDeclaration(getOperation());
}

ParseResult CallOp::parse(OpAsmParser &parser, OperationState &result) {
  bool self = succeeded(parser.parseOptionalKeyword("self"));
  if (self)
    result.addAttribute("self", parser.getBuilder().getUnitAttr());
  OpAsmParser::UnresolvedOperand receiver;
  bool hasReceiver = !self && succeeded(parser.parseOperand(receiver));
  if (succeeded(parser.parseOptionalLSquare())) {
    StringAttr interface;
    if (parser.parseAttribute(interface, "interface", result.attributes) ||
        parser.parseRSquare())
      return failure();
  }
  SmallVector<OpAsmParser::UnresolvedOperand> inputs;
  FunctionType type;
  if (parser.parseOperandList(inputs, OpAsmParser::Delimiter::Paren) ||
      parser.parseOptionalAttrDict(result.attributes) ||
      parser.parseColonType(type))
    return failure();
  SmallVector<OpAsmParser::UnresolvedOperand> operands;
  if (hasReceiver)
    operands.push_back(receiver);
  operands.append(inputs.begin(), inputs.end());
  if (parser.resolveOperands(operands, type.getInputs(),
                             parser.getCurrentLocation(), result.operands))
    return failure();
  result.addAttribute(
      "operandSegmentSizes",
      parser.getBuilder().getDenseI32ArrayAttr(
          {hasReceiver ? 1 : 0, static_cast<int32_t>(inputs.size())}));
  result.addAttribute("function_type", TypeAttr::get(type));
  result.addTypes(type.getResults());
  return success();
}

void CallOp::print(OpAsmPrinter &printer) {
  printer << ' ';
  if (getSelfAttr())
    printer << "self";
  else
    printer.printOperand(getReceiver());
  if (auto interface = getInterfaceAttr()) {
    printer << '[';
    printer.printAttributeWithoutType(interface);
    printer << ']';
  }
  printer << '(' << getInputs() << ')';
  printer.printOptionalAttrDict(
      (*this)->getAttrs(),
      {"self", "interface", "function_type", "operandSegmentSizes"});
  printer << " : ";
  printer.printFunctionalType(getFunctionType().getInputs(),
                              getFunctionType().getResults());
}

LogicalResult CallOp::verify() {
  if (!isValueOwner((*this)->getParentOp()))
    return emitOpError("requires a module graph or ordered body");
  bool self = static_cast<bool>(getSelfAttr());
  bool hasReceiver = static_cast<bool>(getReceiver());
  if (self == hasReceiver)
    return emitOpError("requires exactly one of self or a receiver operand");
  auto interface = getInterfaceAttr();
  if (interface && interface.getValue().empty())
    return emitOpError("interface name must be nonempty");
  if (self && !interface)
    return emitOpError("self call requires a named interface");
  FunctionType type = getFunctionType();
  unsigned payloadOffset = hasReceiver ? 1u : 0u;
  if (type.getNumInputs() != payloadOffset + getInputs().size() ||
      type.getNumResults() != getOutputs().size() ||
      !llvm::equal(type.getInputs().drop_front(payloadOffset),
                   getInputs().getTypes()) ||
      !llvm::equal(type.getResults(), getOutputs().getTypes()))
    return emitOpError("signature must match the call operands and results");
  // Resource signature shapes compare the payload inputs, past the receiver.
  ArrayRef<Type> payloadInputs = type.getInputs().drop_front(payloadOffset);
  auto payload = [&](unsigned i) { return payloadInputs[i]; };
  if (getPortAttr()) {
    bool memoryResult = hasReceiver &&
                        isa<ac::PrimitiveType>(getReceiver().getType());
    if (!memoryResult || !interface || interface.getValue() != "result" ||
        getPortAttr().getInt() < 0)
      return emitOpError(
          "port requires a nonnegative memory result access");
  }
  if (self) {
    if (!isOrderedOwner((*this)->getParentOp()))
      return emitOpError("self method calls require an ordered body");
    auto module = (*this)->getParentOfType<ModuleOp>();
    if (!module)
      return emitOpError("self call requires an enclosing gfir.module");
    MethodOp method = findMethod(module, interface);
    if (!method)
      return emitOpError("self call requires a local Method named by the interface");
    if (method.getFunctionType() != type)
      return emitOpError("self call signature must match the Method signature");
    return success();
  }
  Type receiverType = getReceiver().getType();
  if (isa<ac::ModuleRefType>(receiverType)) {
    if (interface) {
      if (!isOrderedOwner((*this)->getParentOp()))
        return emitOpError("instance method calls require an ordered body");
    } else if (!isa<ModuleOp>((*this)->getParentOp())) {
      return emitOpError("module evaluation requires the module graph");
    }
    return success();
  }
  if (auto queue = dyn_cast<ac::QueueType>(receiverType)) {
    if (!interface)
      return emitOpError("queue access requires an interface");
    StringRef name = interface.getValue();
    Type element = queue.getPayload();
    bool mutating = name == "push" || name == "pop";
    if (mutating && !isOrderedOwner((*this)->getParentOp()))
      return emitOpError("state-changing queue access requires an ordered body");
    if (name == "push") {
      if (payloadInputs.size() != 1 || payload(0) != element ||
          type.getNumResults() != 0)
        return emitOpError("push requires (element) -> ()");
    } else if (name == "pop" || name == "peek") {
      if (payloadInputs.size() != 0 || type.getNumResults() != 1 ||
          type.getResult(0) != element)
        return emitOpError() << name << " requires () -> (element)";
    } else if (name == "status") {
      if (payloadInputs.size() != 0 || type.getNumResults() != 3 ||
          !isa<ac::BitsType>(type.getResult(0)) ||
          !isa<ac::BitsType>(type.getResult(1)) ||
          type.getResult(2) != element)
        return emitOpError("status requires () -> (ready, valid, head)");
    } else {
      return emitOpError() << "unknown queue interface " << name;
    }
    return success();
  }
  if (auto memory = dyn_cast<ac::PrimitiveType>(receiverType)) {
    if (!interface)
      return emitOpError("memory access requires an interface");
    StringRef name = interface.getValue();
    Type element = memory.getPayload();
    bool mutating = name == "request" || name == "write";
    if (mutating && !isOrderedOwner((*this)->getParentOp()))
      return emitOpError("state-changing memory access requires an ordered body");
    if (name == "request") {
      if (payloadInputs.size() != 1 ||
          !isa<ac::BitsType>(payload(0)) || type.getNumResults() != 0)
        return emitOpError("request requires (address) -> ()");
    } else if (name == "write") {
      bool two = payloadInputs.size() == 2 &&
                 isa<ac::BitsType>(payload(0)) && payload(1) == element;
      bool three = payloadInputs.size() == 3 &&
                   isa<ac::BitsType>(payload(0)) && payload(1) == element &&
                   payload(2) == element;
      if (type.getNumResults() != 0 || (!two && !three))
        return emitOpError("write requires (address, data) -> () or "
                           "(address, data, mask) -> ()");
    } else if (name == "result") {
      if (payloadInputs.size() != 0 || type.getNumResults() != 1 ||
          type.getResult(0) != element)
        return emitOpError("result requires () -> (element)");
    } else {
      return emitOpError() << "unknown memory interface " << name;
    }
    return success();
  }
  return emitOpError("receiver must be a module_ref, queue or memory handle");
}

void CallOp::getEffects(
    llvm::SmallVectorImpl<MemoryEffects::EffectInstance> &effects) {
  // A call may touch state, resources, checks and observations. Closed-package
  // analysis resolves the actual receiver before scheduling or emission.
  SideEffects::Resource *resources[] = {ac::SourceStateResource::get(),
                                        ac::SourceQueueResource::get()};
  for (auto *resource : resources) {
    effects.emplace_back(MemoryEffects::Read::get(), resource);
    effects.emplace_back(MemoryEffects::Write::get(), resource);
  }
  effects.emplace_back(MemoryEffects::Write::get(),
                       ac::SourceCheckResource::get());
  effects.emplace_back(MemoryEffects::Write::get(),
                       ac::SourceObservationResource::get());
}

LogicalResult ResultOp::verify() {
  Operation *owner = (*this)->getParentOp();
  if (!isa<ModuleOp>(owner))
    return emitOpError("requires direct gfir.module placement");
  RuleOp rule = findRule(cast<ModuleOp>(owner), getRuleAttr());
  if (!rule)
    return emitOpError("requires a local autonomous Rule");
  int64_t ordinal = getOrdinalAttr().getInt();
  if (ordinal < 0 || uint64_t(ordinal) >= rule.getFunctionType().getNumResults())
    return emitOpError("result ordinal is outside the Rule signature");
  if (getValue().getType() != rule.getFunctionType().getResult(ordinal))
    return emitOpError("result type must match the Rule signature");
  return success();
}

ParseResult ReadOp::parse(OpAsmParser &parser, OperationState &result) {
  OpAsmParser::UnresolvedOperand state;
  SmallVector<Attribute> fields;
  SmallVector<OpAsmParser::UnresolvedOperand> indices;
  SmallVector<Type> indexTypes;
  if (parser.parseOperand(state) ||
      parseProjection(parser, fields, indices, indexTypes))
    return failure();
  FunctionType type;
  if (parser.parseOptionalAttrDict(result.attributes) ||
      parser.parseColonType(type))
    return failure();
  if (type.getNumInputs() != 1 || type.getNumResults() != 1)
    return parser.emitError(parser.getCurrentLocation(),
                            "read requires (state handle) -> (value)");
  if (parser.resolveOperand(state, type.getInput(0), result.operands) ||
      parser.resolveOperands(indices, indexTypes, parser.getCurrentLocation(),
                             result.operands))
    return failure();
  if (!fields.empty())
    result.addAttribute("fields", parser.getBuilder().getArrayAttr(fields));
  result.addTypes({type.getResult(0)});
  return success();
}

void ReadOp::print(OpAsmPrinter &printer) {
  printer << ' ' << getState();
  printProjection(printer, getFieldsAttr(), getIndices());
  printer.printOptionalAttrDict((*this)->getAttrs(), {"fields"});
  printer << " : ";
  printer.printFunctionalType(llvm::SmallVector<Type, 1>{getState().getType()},
                              llvm::SmallVector<Type, 1>{getValue().getType()});
}

LogicalResult ReadOp::verify() {
  if (!isValueOwner((*this)->getParentOp()))
    return emitOpError("requires a module graph or ordered body");
  if (auto fields = getFieldsAttr())
    if (fields.empty() || llvm::any_of(fields, [](Attribute field) {
          return cast<StringAttr>(field).getValue().empty();
        }))
      return emitOpError("field path must contain nonempty names");
  Type payload = getState().getType().getPayload();
  if (getFieldsAttr() == nullptr && getIndices().empty() &&
      getValue().getType() != payload)
    return emitOpError("a whole-state read must have the state payload type");
  return success();
}

void ReadOp::getEffects(
    llvm::SmallVectorImpl<MemoryEffects::EffectInstance> &effects) {
  effects.emplace_back(MemoryEffects::Read::get(),
                       ac::SourceStateResource::get());
}

ParseResult WriteOp::parse(OpAsmParser &parser, OperationState &result) {
  OpAsmParser::UnresolvedOperand state, value;
  SmallVector<Attribute> fields;
  SmallVector<OpAsmParser::UnresolvedOperand> indices;
  SmallVector<Type> indexTypes;
  if (parser.parseOperand(state) ||
      parseProjection(parser, fields, indices, indexTypes) ||
      parser.parseComma() || parser.parseOperand(value) ||
      parser.parseOptionalAttrDict(result.attributes))
    return failure();
  FunctionType type;
  if (parser.parseColonType(type))
    return failure();
  if (type.getNumInputs() != 2 || type.getNumResults() != 0)
    return parser.emitError(parser.getCurrentLocation(),
                            "write requires (state handle, value) -> ()");
  // Operands are stored (handle, value, indices); the functional type lists
  // (handle, value) and the index types are declared inline in the brackets.
  SmallVector<OpAsmParser::UnresolvedOperand> operands{state, value};
  SmallVector<Type> operandTypes{type.getInput(0), type.getInput(1)};
  operands.append(indices.begin(), indices.end());
  operandTypes.append(indexTypes.begin(), indexTypes.end());
  if (parser.resolveOperands(operands, operandTypes, parser.getCurrentLocation(),
                             result.operands))
    return failure();
  if (!fields.empty())
    result.addAttribute("fields", parser.getBuilder().getArrayAttr(fields));
  return success();
}

void WriteOp::print(OpAsmPrinter &printer) {
  printer << ' ' << getState();
  printProjection(printer, getFieldsAttr(), getIndices());
  printer << ", " << getValue();
  printer.printOptionalAttrDict((*this)->getAttrs(), {"fields"});
  printer << " : ";
  printer.printFunctionalType(
      llvm::SmallVector<Type, 3>{getState().getType(), getValue().getType()},
      llvm::ArrayRef<Type>());
}

LogicalResult WriteOp::verify() {
  if (!isOrderedOwner((*this)->getParentOp()))
    return emitOpError("requires an ordered Rule, Method, If, Switch or Loop body");
  if (auto fields = getFieldsAttr())
    if (fields.empty() || llvm::any_of(fields, [](Attribute field) {
          return cast<StringAttr>(field).getValue().empty();
        }))
      return emitOpError("field path must contain nonempty names");
  Type payload = getState().getType().getPayload();
  if (getFieldsAttr() == nullptr && getIndices().empty() &&
      getValue().getType() != payload)
    return emitOpError("a whole-state write must have the state payload type");
  return success();
}

void WriteOp::getEffects(
    llvm::SmallVectorImpl<MemoryEffects::EffectInstance> &effects) {
  effects.emplace_back(MemoryEffects::Write::get(),
                       ac::SourceStateResource::get());
}

ParseResult StructSetOp::parse(OpAsmParser &parser, OperationState &result) {
  OpAsmParser::UnresolvedOperand record, value;
  SmallVector<std::string> names;
  if (parser.parseOperand(record) || parser.parseLSquare() ||
      parser.parseCommaSeparatedList(
          OpAsmParser::Delimiter::None,
          [&]() -> ParseResult {
            std::string field;
            if (failed(parser.parseOptionalString(&field)) || field.empty())
              return failure();
            names.push_back(std::move(field));
            return success();
          }) ||
      parser.parseRSquare() || parser.parseComma() ||
      parser.parseOperand(value) ||
      parser.parseOptionalAttrDict(result.attributes))
    return failure();
  FunctionType type;
  if (parser.parseColonType(type) ||
      parser.resolveOperand(record, type.getInput(0), result.operands) ||
      parser.resolveOperand(value, type.getInput(1), result.operands))
    return failure();
  SmallVector<Attribute> fields;
  for (auto &name : names)
    fields.push_back(parser.getBuilder().getStringAttr(name));
  result.addAttribute("fields", parser.getBuilder().getArrayAttr(fields));
  result.addTypes({type.getResult(0)});
  return success();
}

void StructSetOp::print(OpAsmPrinter &printer) {
  printer << ' ' << getRecord();
  printer << '[';
  llvm::interleaveComma(getFields(), printer, [&](Attribute field) {
    printer.printAttributeWithoutType(field);
  });
  printer << "], " << getValue();
  printer.printOptionalAttrDict((*this)->getAttrs(), {"fields"});
  printer << " : ";
  printer.printFunctionalType(
      llvm::SmallVector<Type, 2>{getRecord().getType(), getValue().getType()},
      llvm::SmallVector<Type, 1>{getResult().getType()});
}

LogicalResult StructSetOp::verify() {
  if (getFields().empty() || llvm::any_of(getFields(), [](Attribute field) {
        return cast<StringAttr>(field).getValue().empty();
      }))
    return emitOpError("field path must contain nonempty names");
  if (getResult().getType() != getRecord().getType())
    return emitOpError("result type must equal the record type");
  return success();
}

ParseResult TableSetOp::parse(OpAsmParser &parser, OperationState &result) {
  OpAsmParser::UnresolvedOperand table, value;
  SmallVector<OpAsmParser::UnresolvedOperand> indices;
  if (parser.parseOperand(table))
    return failure();
  while (succeeded(parser.parseOptionalLSquare())) {
    OpAsmParser::UnresolvedOperand index;
    if (parser.parseOperand(index) || parser.parseRSquare())
      return failure();
    indices.push_back(index);
  }
  if (parser.parseComma() || parser.parseOperand(value) ||
      parser.parseOptionalAttrDict(result.attributes))
    return failure();
  FunctionType type;
  if (parser.parseColonType(type))
    return failure();
  if (type.getNumInputs() != 2 + indices.size() || type.getNumResults() != 1)
    return parser.emitError(parser.getCurrentLocation(),
                            "table.set requires (table, indices..., value) -> (table)");
  // Operands are stored (table, value, indices) while the functional type
  // lists (table, indices..., value); resolve pairwise in storage order.
  SmallVector<OpAsmParser::UnresolvedOperand> operands{table, value};
  SmallVector<Type> types{type.getInput(0), type.getInput(1 + indices.size())};
  operands.append(indices.begin(), indices.end());
  for (unsigned i = 0; i < indices.size(); ++i)
    types.push_back(type.getInput(1 + i));
  if (parser.resolveOperands(operands, types, parser.getCurrentLocation(),
                             result.operands))
    return failure();
  result.addTypes({type.getResult(0)});
  return success();
}

void TableSetOp::print(OpAsmPrinter &printer) {
  printer << ' ' << getTable();
  for (Value index : getIndices())
    printer << '[' << index << ']';
  printer << ", " << getValue();
  printer.printOptionalAttrDict((*this)->getAttrs(),
                                {"operandSegmentSizes"});
  printer << " : ";
  llvm::SmallVector<Type, 5> inputs{getTable().getType()};
  for (Value index : getIndices())
    inputs.push_back(index.getType());
  inputs.push_back(getValue().getType());
  printer.printFunctionalType(inputs, llvm::SmallVector<Type, 1>{getResult().getType()});
}

LogicalResult TableSetOp::verify() {
  auto tableType = getTable().getType();
  if (getIndices().size() != tableType.getShape().size())
    return emitOpError("index count must equal the table rank");
  if (getValue().getType() != tableType.getElementType())
    return emitOpError("value type must equal the table element type");
  if (getResult().getType() != tableType)
    return emitOpError("result type must equal the table type");
  return success();
}

ParseResult IfOp::parse(OpAsmParser &parser, OperationState &result) {
  OpAsmParser::UnresolvedOperand predicate;
  Type type;
  if (parser.parseOperand(predicate) ||
      parser.parseOptionalAttrDict(result.attributes) ||
      parser.parseColonType(type) || parser.parseArrowTypeList(result.types) ||
      parser.resolveOperand(predicate, type, result.operands) ||
      parser.parseRegion(*result.addRegion()) || parser.parseKeyword("else"))
    return failure();
  return parser.parseRegion(*result.addRegion());
}

void IfOp::print(OpAsmPrinter &printer) {
  printer << ' ' << getPredicate();
  printer.printOptionalAttrDict((*this)->getAttrs());
  printer << " : " << getPredicate().getType() << " -> (";
  llvm::interleaveComma(getResultTypes(), printer);
  printer << ") ";
  printer.printRegion(getThenBody(), false, true);
  printer << " else ";
  printer.printRegion(getElseBody(), false, true);
}

LogicalResult IfOp::verify() {
  if (!isOrderedOwner((*this)->getParentOp()) &&
      !isa<mlir::func::FuncOp>((*this)->getParentOp()))
    return emitOpError("requires an ordered body or pure helper");
  for (Region *arm : {&getThenBody(), &getElseBody()})
    if (!arm->hasOneBlock() || arm->front().getNumArguments() != 0)
      return emitOpError("each arm requires one block without arguments");
  return success();
}

LogicalResult IfOp::verifyRegions() {
  if (failed(verifyOrderedTerminator(*this, getThenBody())))
    return failure();
  return verifyOrderedTerminator(*this, getElseBody());
}

ParseResult SwitchOp::parse(OpAsmParser &parser, OperationState &result) {
  OpAsmParser::UnresolvedOperand subject;
  Type subjectType;
  if (parser.parseOperand(subject) ||
      parser.parseOptionalAttrDict(result.attributes) ||
      parser.parseColonType(subjectType) ||
      parser.parseArrowTypeList(result.types) ||
      parser.resolveOperand(subject, subjectType, result.operands))
    return failure();
  auto &builder = parser.getBuilder();
  SmallVector<int64_t> keys;
  SmallVector<int32_t> counts;
  // The default region is declared first in the operation, so materialize it
  // up front and append the case regions behind it in textual order.
  Region &defaultRegion = *result.addRegion();
  SmallVector<std::unique_ptr<Region>> caseRegions;
  while (succeeded(parser.parseOptionalKeyword("case"))) {
    if (parser.parseLSquare())
      return failure();
    int32_t count = 0;
    if (parser.parseCommaSeparatedList(
            OpAsmParser::Delimiter::None,
            [&]() -> ParseResult {
              int64_t key;
              if (parser.parseInteger(key))
                return failure();
              keys.push_back(key);
              ++count;
              return success();
            }) ||
        parser.parseRSquare())
      return failure();
    if (count == 0)
      return parser.emitError(parser.getCurrentLocation(),
                              "each case requires at least one key");
    counts.push_back(count);
    caseRegions.push_back(std::make_unique<Region>());
    if (parser.parseRegion(*caseRegions.back()))
      return failure();
  }
  if (counts.empty())
    return parser.emitError(parser.getCurrentLocation(),
                            "switch requires at least one case");
  if (parser.parseKeyword("default") || parser.parseRegion(defaultRegion))
    return failure();
  for (auto &caseRegion : caseRegions)
    result.addRegion(std::move(caseRegion));
  result.addAttribute("case_counts", builder.getDenseI32ArrayAttr(counts));
  result.addAttribute("keys", builder.getDenseI64ArrayAttr(keys));
  return success();
}

void SwitchOp::print(OpAsmPrinter &printer) {
  printer << ' ' << getSubject();
  printer.printOptionalAttrDict((*this)->getAttrs(), {"case_counts", "keys"});
  printer << " : " << getSubject().getType() << " -> (";
  llvm::interleaveComma(getResultTypes(), printer);
  printer << ')';
  ArrayRef<int64_t> keys = getKeys();
  unsigned keyIndex = 0;
  for (auto [index, region] : llvm::enumerate(getCaseRegions())) {
    unsigned count = getCaseCounts()[index];
    printer << " case [";
    llvm::interleaveComma(keys.slice(keyIndex, count), printer,
                          [&](int64_t key) { printer << key; });
    printer << "] ";
    printer.printRegion(region, /*printEntryBlockArgs=*/false,
                        /*printBlockTerminators=*/true);
    keyIndex += count;
  }
  printer << " default ";
  printer.printRegion(getDefaultRegion(), /*printEntryBlockArgs=*/false,
                      /*printBlockTerminators=*/true);
}

LogicalResult SwitchOp::verify() {
  if (!isOrderedOwner((*this)->getParentOp()))
    return emitOpError("requires an ordered body");
  ArrayRef<int32_t> counts = getCaseCounts();
  if (counts.empty())
    return emitOpError("requires at least one case region");
  if (counts.size() != getNumRegions() - 1)
    return emitOpError("case_counts must size every case region");
  unsigned total = 0;
  for (auto count : counts) {
    if (count <= 0)
      return emitOpError("each case requires at least one key");
    total += count;
  }
  if (total != getKeys().size())
    return emitOpError("keys must match the case_counts segmentation");
  for (Region &region : getCaseRegions())
    if (region.front().getNumArguments() != 0)
      return emitOpError("case regions must not take block arguments");
  if (getDefaultRegion().front().getNumArguments() != 0)
    return emitOpError("the default region must not take block arguments");
  return success();
}

LogicalResult SwitchOp::verifyRegions() {
  for (Region &region : getCaseRegions())
    if (failed(verifyOrderedTerminator(*this, region)))
      return failure();
  return verifyOrderedTerminator(*this, getDefaultRegion());
}

ParseResult LoopOp::parse(OpAsmParser &parser, OperationState &result) {
  IntegerAttr count;
  SmallVector<OpAsmParser::UnresolvedOperand> initial;
  FunctionType signature;
  if (parser.parseKeyword("range") ||
      parser.parseAttribute(count, parser.getBuilder().getI64Type(),
                            "trip_count", result.attributes) ||
      parser.parseKeyword("init") ||
      parser.parseOperandList(initial, OpAsmParser::Delimiter::Paren) ||
      parser.parseOptionalAttrDict(result.attributes) ||
      parser.parseColonType(signature) ||
      parser.resolveOperands(initial, signature.getInputs(),
                             parser.getCurrentLocation(), result.operands))
    return failure();
  result.addTypes(signature.getResults());
  return parser.parseRegion(*result.addRegion());
}

void LoopOp::print(OpAsmPrinter &printer) {
  printer << " range ";
  printer.printAttributeWithoutType(getTripCountAttr());
  printer << " init(" << getInitial() << ')';
  printer.printOptionalAttrDict((*this)->getAttrs(), {"trip_count"});
  printer << " : ";
  printer.printFunctionalType(getInitial().getTypes(), getResultTypes());
  printer << ' ';
  printer.printRegion(getBody(), true, true);
}

LogicalResult LoopOp::verify() {
  if (!isa<RuleOp, MethodOp, IfOp, SwitchOp, LoopOp>((*this)->getParentOp()))
    return emitOpError("requires an ordered body");
  if (getTripCountAttr().getInt() < 0)
    return emitOpError("range requires a nonnegative i64 trip count");
  if (getNumResults() != getInitial().size() + 1 ||
      !llvm::equal(getInitial().getTypes(), getResults().drop_back().getTypes()) ||
      !isa<ac::BitsType>(getResults().back().getType()))
    return emitOpError("results must preserve carried types followed by natural Bits");
  if (!getBody().hasOneBlock())
    return emitOpError("requires one ordered body block");
  auto arguments = getBody().front().getArguments();
  if (arguments.size() != getInitial().size() + 1 ||
      !arguments.front().getType().isSignlessInteger(64) ||
      !llvm::equal(llvm::map_range(arguments.drop_front(),
                                  [](BlockArgument arg) { return arg.getType(); }),
                   getInitial().getTypes()))
    return emitOpError("body arguments must be i64 ordinal followed by exact carried types");
  return success();
}

LogicalResult LoopOp::verifyRegions() {
  auto &body = getBody().front();
  if (body.empty() || !isa<StepOp>(body.back()))
    return emitOpError("body must end with gfir.step");
  return success();
}

ParseResult StepOp::parse(OpAsmParser &parser, OperationState &result) {
  SmallVector<OpAsmParser::UnresolvedOperand, 4> values;
  SmallVector<Type, 1> valueTypes;
  if (parser.parseLParen())
    return failure();
  SMLoc valuesLoc = parser.getCurrentLocation();
  if (parser.parseOperandList(values) || parser.parseRParen() ||
      parser.parseOptionalAttrDict(result.attributes) || parser.parseColon() ||
      parser.parseLParen())
    return failure();
  // A loop without carried values prints the empty type list `()`, which the
  // declarative type-list parser cannot read back; accept it explicitly.
  if (failed(parser.parseOptionalRParen()) &&
      (parser.parseTypeList(valueTypes) || parser.parseRParen()))
    return failure();
  SmallVector<OpAsmParser::UnresolvedOperand, 1> breakIf;
  SmallVector<Type, 1> breakIfTypes;
  SMLoc breakIfLoc = parser.getCurrentLocation();
  if (succeeded(parser.parseOptionalKeyword("break_if"))) {
    OpAsmParser::UnresolvedOperand predicate;
    Type type;
    breakIfLoc = parser.getCurrentLocation();
    if (parser.parseOperand(predicate) || parser.parseColon() ||
        parser.parseType(type))
      return failure();
    breakIf.push_back(predicate);
    breakIfTypes.push_back(type);
  }
  result.addAttribute("operandSegmentSizes",
                      parser.getBuilder().getDenseI32ArrayAttr(
                          {int32_t(values.size()), int32_t(breakIf.size())}));
  if (parser.resolveOperands(values, valueTypes, valuesLoc, result.operands) ||
      parser.resolveOperands(breakIf, breakIfTypes, breakIfLoc,
                             result.operands))
    return failure();
  return success();
}

void StepOp::print(OpAsmPrinter &printer) {
  printer << '(' << getValues() << ')';
  printer.printOptionalAttrDict((*this)->getAttrs(), {"operandSegmentSizes"});
  printer << " : (";
  llvm::interleaveComma(getValues().getTypes(), printer,
                        [&](Type type) { printer.printType(type); });
  printer << ')';
  if (Value breakIf = getBreakIf()) {
    printer << " break_if " << breakIf << " : ";
    printer.printType(breakIf.getType());
  }
}

LogicalResult StepOp::verify() {
  auto loop = dyn_cast<LoopOp>((*this)->getParentOp());
  if (!loop || &(*this)->getBlock()->back() != getOperation())
    return emitOpError("must terminate a gfir.loop body");
  if (!llvm::equal(getValues().getTypes(), loop.getInitial().getTypes()))
    return emitOpError("values must exactly match loop carried types");
  if (getBreakIf() && !isa<ac::BitsType>(getBreakIf().getType()))
    return emitOpError("break_if requires a Bits predicate");
  return success();
}

LogicalResult OrdinalBitsOp::verify() {
  auto argument = dyn_cast<BlockArgument>(getOrdinal());
  if (!isa<LoopOp>((*this)->getParentOp()) || !argument ||
      argument.getOwner() != (*this)->getBlock() || argument.getArgNumber() != 0)
    return emitOpError("requires the enclosing loop's ordinal argument");
  return success();
}

LogicalResult GuardOp::verify() {
  if (!orderedStatementOwner(getOperation()))
    return emitOpError("requires a Rule or Method body");
  return success();
}

void GuardOp::getEffects(
    llvm::SmallVectorImpl<MemoryEffects::EffectInstance> &effects) {
  // Guard controls whether the enclosing transaction continues. It records no
  // check event, but generic transforms must not erase or freely reorder it.
  effects.emplace_back(MemoryEffects::Write::get());
}

ParseResult EffectOp::parse(OpAsmParser &parser, OperationState &result) {
  StringRef kind;
  if (parser.parseKeyword(&kind))
    return failure();
  result.addAttribute("kind", parser.getBuilder().getStringAttr(kind));
  SmallVector<OpAsmParser::UnresolvedOperand> values;
  SmallVector<Type> types;
  if (kind == "assert") {
    if (parser.parseOperand(values.emplace_back()) ||
        parser.parseOptionalAttrDict(result.attributes) ||
        parser.parseColonType(types.emplace_back()))
      return failure();
  } else {
    if (parser.parseOperandList(values, OpAsmParser::Delimiter::Paren) ||
        parser.parseOptionalAttrDict(result.attributes) ||
        parser.parseColon() || parser.parseLParen())
      return failure();
    if (failed(parser.parseOptionalRParen()) &&
        (parser.parseTypeList(types) || parser.parseRParen()))
      return failure();
  }
  return parser.resolveOperands(values, types, parser.getCurrentLocation(), result.operands);
}

void EffectOp::print(OpAsmPrinter &printer) {
  printer << ' ' << getKind();
  if (getKind() == "assert" && getValues().size() == 1) {
    printer << ' ' << getValues().front();
    printer.printOptionalAttrDict((*this)->getAttrs(), {"kind"});
    printer << " : " << getValues().front().getType();
    return;
  }
  printer << '(' << getValues() << ')';
  printer.printOptionalAttrDict((*this)->getAttrs(), {"kind"});
  printer << " : (";
  llvm::interleaveComma(getValues().getTypes(), printer);
  printer << ')';
}

LogicalResult EffectOp::verify() {
  if (!orderedStatementOwner(getOperation()))
    return emitOpError("effect requires a Rule or Method body");
  if (getKind() == "assert") {
    if (getValues().size() != 1 || !isa<ac::BitsType>(getValues().front().getType()) ||
        getSpecAttr())
      return emitOpError("assertion requires one Bits predicate and no spec");
  } else if (getKind() == "log" || getKind() == "report") {
    if (!getSpecAttr() || getMessageAttr())
      return emitOpError("log and report require a spec without a message");
    if (llvm::any_of(getValues(), [](Value value) {
          return !isa<ac::BitsType, ac::EnumType>(value.getType());
        }))
      return emitOpError("observed values must be Bits or enum scalars");
  } else {
    return emitOpError("effect requires assert, log or report");
  }
  return success();
}

void EffectOp::getEffects(
    llvm::SmallVectorImpl<MemoryEffects::EffectInstance> &effects) {
  SideEffects::Resource *resource = getKind() == "assert"
      ? static_cast<SideEffects::Resource *>(ac::SourceCheckResource::get())
      : ac::SourceObservationResource::get();
  effects.emplace_back(MemoryEffects::Write::get(), resource);
}

LogicalResult YieldOp::verify() {
  auto *owner = (*this)->getParentOp();
  if (!isValueOwner(owner) || isa<LoopOp>(owner))
    return emitOpError("requires a module graph or ordered body ending with yield");
  if (&(*this)->getBlock()->back() != getOperation())
    return emitOpError("must terminate its body");
  if (auto branch = dyn_cast<IfOp>(owner)) {
    if (!llvm::equal(getValues().getTypes(), branch.getResultTypes()))
      return emitOpError("values must match the conditional results");
    return success();
  }
  if (auto dispatch = dyn_cast<SwitchOp>(owner)) {
    if (!llvm::equal(getValues().getTypes(), dispatch.getResultTypes()))
      return emitOpError("values must match the dispatch results");
    return success();
  }
  auto type = cast<FunctionType>(
      owner->getAttrOfType<TypeAttr>("function_type").getValue());
  if (!llvm::equal(getValues().getTypes(), type.getResults()))
    return emitOpError("values must match the function results");
  return success();
}

ParseResult RuleOp::parse(OpAsmParser &parser, OperationState &result) {
  StringAttr name;
  SmallVector<OpAsmParser::Argument> arguments;
  SmallVector<Type> resultTypes;
  if (parser.parseSymbolName(name, "sym_name", result.attributes) ||
      parser.parseCommaSeparatedList(
          OpAsmParser::Delimiter::Paren,
          [&]() { return parseCaptureBinding(parser, result, arguments); }) ||
      parser.parseArrowTypeList(resultTypes) ||
      parser.parseOptionalAttrDictWithKeyword(result.attributes))
    return failure();
  SmallVector<Type> inputs;
  for (const auto &argument : arguments)
    inputs.push_back(argument.type);
  result.addAttribute("function_type",
                      TypeAttr::get(parser.getBuilder().getFunctionType(
                          inputs, resultTypes)));
  return parser.parseRegion(*result.addRegion(), arguments,
                            /*enableNameShadowing=*/true);
}

void RuleOp::print(OpAsmPrinter &printer) {
  printer << ' ';
  printer.printSymbolName(getSymName());
  printer << '(';
  llvm::interleaveComma(llvm::zip_equal(getBody().front().getArguments(),
                                        getCaptures()),
                        printer, [&](auto pair) {
                          printCaptureBinding(printer, std::get<0>(pair),
                                              std::get<1>(pair));
                        });
  printer << ") -> (";
  llvm::interleaveComma(getFunctionType().getResults(), printer,
                        [&](Type type) { printer.printType(type); });
  printer << ')';
  printer.printOptionalAttrDictWithKeyword(
      (*this)->getAttrs(), {"sym_name", "function_type"});
  printer << ' ';
  printer.printRegion(getBody(), /*printEntryBlockArgs=*/false,
                      /*printBlockTerminators=*/true);
}

LogicalResult RuleOp::verify() {
  if (!llvm::equal(getCaptures().getTypes(), getFunctionType().getInputs()))
    return emitOpError("capture types must match the Rule inputs");
  if (llvm::any_of(getCaptures(), [&](Value capture) {
        return capture.getParentBlock() != (*this)->getBlock();
      }))
    return emitOpError("captures must be values in the owning Module graph");
  if (!isa<ModuleOp>((*this)->getParentOp()))
    return emitOpError("requires direct gfir.module placement");
  if (!getBody().hasOneBlock())
    return emitOpError("requires one ordered body block");
  if (!llvm::equal(getBody().front().getArgumentTypes(),
                   getFunctionType().getInputs()))
    return emitOpError("body arguments must match the Rule inputs");
  return success();
}

LogicalResult RuleOp::verifyRegions() {
  return verifyOrderedTerminator(*this, getBody());
}

ParseResult MethodOp::parse(OpAsmParser &parser, OperationState &result) {
  StringAttr name;
  SmallVector<OpAsmParser::Argument> arguments, captureArguments;
  SmallVector<Type> resultTypes;
  if (parser.parseSymbolName(name, "sym_name", result.attributes) ||
      parser.parseArgumentList(arguments, OpAsmParser::Delimiter::Paren,
                               /*allowType=*/true))
    return failure();
  if (succeeded(parser.parseOptionalLSquare())) {
    if (parser.parseCommaSeparatedList(
            OpAsmParser::Delimiter::None,
            [&]() {
              return parseCaptureBinding(parser, result, captureArguments);
            }) ||
        parser.parseRSquare())
      return failure();
  }
  if (parser.parseArrowTypeList(resultTypes) ||
      parser.parseOptionalAttrDictWithKeyword(result.attributes))
    return failure();
  SmallVector<Type> inputs;
  for (const auto &argument : arguments)
    inputs.push_back(argument.type);
  result.addAttribute("function_type",
                      TypeAttr::get(parser.getBuilder().getFunctionType(
                          inputs, resultTypes)));
  SmallVector<OpAsmParser::Argument> blockArguments(arguments);
  blockArguments.append(captureArguments.begin(), captureArguments.end());
  return parser.parseRegion(*result.addRegion(), blockArguments,
                            /*enableNameShadowing=*/true);
}

void MethodOp::print(OpAsmPrinter &printer) {
  printer << ' ';
  printer.printSymbolName(getSymName());
  auto blockArguments = getBody().front().getArguments();
  unsigned explicitCount = getFunctionType().getNumInputs();
  printer << '(';
  llvm::interleaveComma(blockArguments.take_front(explicitCount), printer,
                        [&](BlockArgument argument) {
                          printer.printRegionArgument(argument);
                        });
  printer << ')';
  if (!getCaptures().empty()) {
    printer << '[';
    llvm::interleaveComma(
        llvm::zip_equal(blockArguments.slice(explicitCount, getCaptures().size()),
                        getCaptures()),
        printer, [&](auto pair) {
          printCaptureBinding(printer, std::get<0>(pair), std::get<1>(pair));
        });
    printer << ']';
  }
  printer << " -> (";
  llvm::interleaveComma(getFunctionType().getResults(), printer,
                        [&](Type type) { printer.printType(type); });
  printer << ')';
  printer.printOptionalAttrDictWithKeyword(
      (*this)->getAttrs(), {"sym_name", "function_type"});
  printer << ' ';
  printer.printRegion(getBody(), /*printEntryBlockArgs=*/false,
                      /*printBlockTerminators=*/true);
}

LogicalResult MethodOp::verify() {
  if (!isa<ModuleOp>((*this)->getParentOp()))
    return emitOpError("requires direct gfir.module placement");
  FunctionType signature = getFunctionType();
  if (!getBody().hasOneBlock())
    return emitOpError("requires one ordered body block");
  auto blockArguments = getBody().front().getArguments();
  if (blockArguments.size() != signature.getNumInputs() + getCaptures().size())
    return emitOpError("body arguments must be the explicit arguments "
                       "followed by the captures");
  if (!llvm::equal(llvm::map_range(blockArguments.take_front(signature.getNumInputs()),
                                  [](BlockArgument arg) { return arg.getType(); }),
                   signature.getInputs()) ||
      !llvm::equal(llvm::map_range(blockArguments.drop_front(signature.getNumInputs()),
                                  [](BlockArgument arg) { return arg.getType(); }),
                   getCaptures().getTypes()))
    return emitOpError("body argument types must match the signature "
                       "and the captures");
  if (llvm::any_of(getCaptures(), [&](Value capture) {
        return capture.getParentBlock() != (*this)->getBlock();
      }))
    return emitOpError("captures must be values in the owning Module graph");
  return success();
}

LogicalResult MethodOp::verifyRegions() {
  return verifyOrderedTerminator(*this, getBody());
}

ParseResult RootOp::parse(OpAsmParser &parser, OperationState &result) {
  FlatSymbolRefAttr callee;
  StringAttr kind;
  if (parser.parseAttribute(callee, "callee", result.attributes) ||
      parser.parseKeyword("kind") ||
      parser.parseAttribute(kind, "kind", result.attributes) ||
      parser.parseOptionalAttrDict(result.attributes))
    return failure();
  for (auto [qualified, local] : {
           std::pair{"ac.system_samples", "system_samples"},
           std::pair{"ac.execution_policy", "execution_policy"}}) {
    if (Attribute mapped = result.attributes.erase(qualified)) {
      if (result.attributes.get(local))
        return parser.emitError(parser.getCurrentLocation(),
                                "duplicate root attribute ")
               << local;
      result.attributes.set(local, mapped);
    }
  }
  return success();
}

void RootOp::print(OpAsmPrinter &printer) {
  printer << ' ';
  printer.printAttributeWithoutType(getCalleeAttr());
  printer << " kind ";
  printer.printAttributeWithoutType(getKindAttr());
  NamedAttrList attributes((*this)->getAttrs());
  attributes.erase("callee");
  attributes.erase("kind");
  if (Attribute samples = attributes.erase("system_samples"))
    attributes.set("ac.system_samples", samples);
  printer.printOptionalAttrDict(attributes.getAttrs());
}

LogicalResult RootOp::verify() {
  if (!isa<mlir::ModuleOp>((*this)->getParentOp()))
    return emitOpError("requires package placement");
  if (getKind() != "module" && getKind() != "system")
    return emitOpError("kind must be module or system");
  auto callee = dyn_cast_or_null<ModuleOp>(
      SymbolTable::lookupNearestSymbolFrom(getOperation(), getCalleeAttr()));
  if (!callee)
    return emitOpError("requires a local structured module");
  if (getKind() == "system" &&
      (callee.getFunctionType().getNumInputs() != 0 ||
       callee.getFunctionType().getNumResults() != 0))
    return emitOpError("a system root must select a closed module signature");
  return success();
}

} // namespace acir::gfir
