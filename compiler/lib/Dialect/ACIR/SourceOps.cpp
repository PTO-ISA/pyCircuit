#include "pycircuit/Dialect/ACIR/ACIROps.h"
#include "IR/LoopStepAssembly.h"
#include "Dialect/ACIR/ACIRSourceContracts.h"
#include "pycircuit/Dialect/ACIR/SourceEffects.h"
#include "pycircuit/Dialect/ACIR/SourceIdentifier.h"
#include "mlir/IR/BuiltinOps.h"
#include "mlir/Dialect/Func/IR/FuncOps.h"
#include "mlir/IR/OpImplementation.h"
#include "mlir/IR/SymbolTable.h"
#include "llvm/ADT/DenseSet.h"
#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/StringSet.h"
#include <memory>

using namespace mlir;

namespace acir::ac {

// ---------------------------------------------------------------------------
// ACIR. One unit per Python source file; the verifiers
// below prove local structure only (types, region shapes, names, placement).
// Cross-unit visibility, interface freshness and acyclic call graphs belong
// to the unit validator and the link stage.
// ---------------------------------------------------------------------------

SourceRuleOp findSourceRule(SourceModuleOp module, FlatSymbolRefAttr name) {
  for (auto rule : module.getBody().front().getOps<SourceRuleOp>())
    if (rule.getSymName() == name.getValue())
      return rule;
  return {};
}

SourceMethodOp findSourceMethod(SourceModuleOp module, StringAttr name) {
  for (auto method : module.getBody().front().getOps<SourceMethodOp>())
    if (method.getSymName() == name.getValue())
      return method;
  return {};
}

namespace {

bool isOrderedOwner(Operation *op) {
  return isa<SourceRuleOp, SourceMethodOp, SourceIfOp, SourceLoopOp, SourceMatchOp>(op);
}

bool isValueOwner(Operation *op) {
  return isa<SourceModuleOp>(op) || isOrderedOwner(op);
}

// The rule or method whose ordered body (possibly nested through control
// regions) contains this statement, or null.
Operation *orderedStatementOwner(Operation *op) {
  Operation *owner = op->getParentOp();
  while (isa_and_nonnull<SourceIfOp, SourceLoopOp, SourceMatchOp>(owner))
    owner = owner->getParentOp();
  return isa_and_nonnull<SourceRuleOp, SourceMethodOp>(owner) ? owner : nullptr;
}

bool isInGuardRegion(Operation *op) {
  for (Operation *current = op; current; current = current->getParentOp()) {
    Operation *parent = current->getParentOp();
    if (auto rule = dyn_cast_or_null<SourceRuleOp>(parent)) {
      if (!rule.getGuard().empty() &&
          current->getParentRegion() == &rule.getGuard().front())
        return true;
    } else if (auto method = dyn_cast_or_null<SourceMethodOp>(parent)) {
      if (!method.getGuard().empty() &&
          current->getParentRegion() == &method.getGuard().front())
        return true;
    }
  }
  return false;
}

LogicalResult verifyOrderedTerminator(Operation *op, Region &body) {
  if (body.front().empty() || !isa<SourceYieldOp>(body.front().back()))
    return op->emitOpError("ordered body must end with ac.source.yield");
  return success();
}

LogicalResult verifyModuleDeclaration(Operation *op) {
  if (!isa<SourceModuleOp>(op->getParentOp()))
    return op->emitOpError("requires direct ac.source.module placement");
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

static ParseResult parseModuleAttributes(OpAsmParser &parser,
                                         NamedAttrList &attributes) {
  if (parser.parseOptionalAttrDictWithKeyword(attributes))
    return failure();
  // Check before generated property conversion turns a bad optional value
  // into an absent role.
  if (auto role = attributes.get("root_kind"); role && !isa<StringAttr>(role))
    return parser.emitError(parser.getNameLoc(), "root_kind must be a string");
  return success();
}

ParseResult SourceModuleOp::parse(OpAsmParser &parser, OperationState &result) {
  StringAttr name;
  SmallVector<OpAsmParser::Argument> arguments;
  SmallVector<Type> resultTypes;
  if (parser.parseSymbolName(name, "sym_name", result.attributes) ||
      parser.parseArgumentList(arguments, OpAsmParser::Delimiter::Paren,
                               /*allowType=*/true) ||
      parser.parseArrowTypeList(resultTypes) ||
      parseModuleAttributes(parser, result.attributes))
    return failure();
  for (auto [qualified, local] : {std::pair{"ac.system_samples", "system_samples"}}) {
    if (Attribute mapped = result.attributes.erase(qualified)) {
      if (result.attributes.get(local))
        return parser.emitError(parser.getCurrentLocation(),
                                "duplicate module attribute ")
               << local;
      result.attributes.set(local, mapped);
    }
  }
  SmallVector<Type> inputTypes;
  for (const auto &argument : arguments)
    inputTypes.push_back(argument.type);
  result.addAttribute("function_type",
                      TypeAttr::get(parser.getBuilder().getFunctionType(
                          inputTypes, resultTypes)));
  return parser.parseRegion(*result.addRegion(), arguments,
                            /*enableNameShadowing=*/true);
}

void SourceModuleOp::print(OpAsmPrinter &printer) {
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
  NamedAttrList attributes((*this)->getAttrs());
  attributes.erase("sym_name");
  attributes.erase("function_type");
  if (Attribute samples = attributes.erase("system_samples"))
    attributes.set("ac.system_samples", samples);
  printer.printOptionalAttrDictWithKeyword(attributes.getAttrs());
  printer << ' ';
  printer.printRegion(getBody(), /*printEntryBlockArgs=*/false,
                      /*printBlockTerminators=*/true);
}

static LogicalResult verifyResultKinds(Operation *op, DictionaryAttr kinds,
                                       ArrayAttr names, TypeRange types,
                                       StringRef attribute = "result_kinds",
                                       StringRef subject = "result") {
  if (!kinds)
    return success();
  unsigned matched = 0;
  for (auto [name, type] : llvm::zip_equal(names, types)) {
    Attribute raw = kinds.get(cast<StringAttr>(name).getValue());
    if (!raw)
      continue;
    ++matched;
    auto bits = dyn_cast<ac::BitsType>(type);
    auto kind = dyn_cast<StringAttr>(raw);
    if (!bits || !kind || (kind.getValue() != "fixed_bits" &&
                           kind.getValue() != "boolean" &&
                           kind.getValue() != "integer"))
      return op->emitOpError() << attribute << " must name a Bits " << subject
                               << " and its source kind";
    if (kind.getValue() == "boolean") {
      auto width = bits.getLiteralWidth();
      if (!width || width.getCanonicalValue() != "1")
        return op->emitOpError() << "boolean source " << subject << "s require Bits1";
    }
  }
  if (matched != kinds.size())
    return op->emitOpError() << attribute << " must refer to distinct declared "
                             << subject << "s";
  return success();
}

static LogicalResult verifyMethodValueKinds(Operation *op, Attribute raw,
                                            TypeRange types, StringRef attribute,
                                            StringRef subject) {
  if (!raw)
    return success();
  auto kinds = dyn_cast<DictionaryAttr>(raw);
  if (!kinds)
    return op->emitOpError() << "Method " << attribute << " must be a dictionary";
  Builder builder(op->getContext());
  SmallVector<Attribute> ordinals;
  for (size_t ordinal = 0; ordinal < types.size(); ++ordinal)
    ordinals.push_back(builder.getStringAttr(std::to_string(ordinal)));
  return verifyResultKinds(op, kinds, builder.getArrayAttr(ordinals), types,
                           attribute, subject);
}

static LogicalResult verifyModuleReturnForm(Operation *op, FunctionType signature) {
  Attribute raw = op->getAttr("ac.return_form");
  if (!raw)
    return success();
  auto form = dyn_cast<StringAttr>(raw);
  if (!form || (form.getValue() != "tuple" && form.getValue() != "mapping") ||
      signature.getNumResults() == 0)
    return op->emitOpError("ac.return_form requires a tuple or mapping with outputs");
  return success();
}

LogicalResult SourceModuleOp::verify() {
  if (!isa<mlir::ModuleOp>((*this)->getParentOp()))
    return emitOpError("requires unit placement");
  if (auto owner = getSourceOwnerAttr())
    if (failed(ac::detail::verifySourceOwner(owner,
                                             [&] { return emitOpError(); })))
      return failure();
  FunctionType signature = getFunctionType();
  if (failed(verifyModuleReturnForm(getOperation(), signature)))
    return failure();
  if (getInputNames().size() != signature.getNumInputs() ||
      getOutputNames().size() != signature.getNumResults())
    return emitOpError("port name counts must match the function signature");
  if (failed(verifyResultKinds(*this, getArgumentKindsAttr(), getInputNames(),
                               signature.getInputs(), "argument_kinds", "argument")) ||
      failed(verifyResultKinds(*this, getResultKindsAttr(), getOutputNames(),
                               signature.getResults())))
    return failure();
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
      return emitOpError("v1 admits at most one clock domain");
  }
  if (auto raw = (*this)->getAttr("ac.clock_rates")) {
    auto rates = dyn_cast<DictionaryAttr>(raw);
    if (!rates || rates.empty() || !getRootKindAttr() ||
        getRootKindAttr().getValue() != "system" || getSystemSamplesAttr())
      return emitOpError("clock rates require a System without sample rows");
    for (auto item : rates) {
      auto hz = dyn_cast<IntegerAttr>(item.getValue());
      if (!hz || !hz.getType().isSignlessInteger(64) || hz.getInt() <= 0 ||
          item.getName().getValue().empty() ||
          item.getName().getValue().contains('\0'))
        return emitOpError("each named clock requires a positive integer rate");
    }
  }
  if (auto rootKind = getRootKindAttr()) {
    if (rootKind.getValue() != "module" && rootKind.getValue() != "system")
      return emitOpError("root_kind must be module or system");
    if (rootKind.getValue() == "system" &&
        (signature.getNumInputs() != 0 || signature.getNumResults() != 0 ||
         (getParametersAttr() && !getParametersAttr().empty())))
      return emitOpError("a system definition takes no inputs, outputs or "
                         "parameters");
  }
  if (!getBody().hasOneBlock())
    return emitOpError("requires one body block");
  if (!llvm::equal(getBody().front().getArgumentTypes(), signature.getInputs()))
    return emitOpError("body arguments must match the function inputs");
  return success();
}

LogicalResult StaticGetOp::verify() {
  auto count = getIndices().size();
  if (getKind() == "literal") {
    if (!isa<BitsType>(getResult().getType()) || getValues().empty() ||
        !getDrivers().empty() || count || !getSources().empty() ||
        !llvm::all_of(getValues(), [](Attribute a) { return isa<MathIntAttr>(a); }))
      return emitOpError("expected a nonempty vector of static integer literals");
    return success();
  }
  if (!getValues().empty() || !count ||
      llvm::any_of(getIndices(), [](int32_t i) { return i < 0; }))
    return emitOpError("requires nonnegative construction indices");
  if (getKind() == "extract") {
    if (getDrivers().size() != 1 || !getSources().empty() ||
        !isa<BitsType>(getDrivers().front().getType()) ||
        !isa<BitsType>(getResult().getType()))
      return emitOpError("expected one Bits operand and a Bits result");
    return success();
  }
  if (getKind() != "select" || getSources().size() != count ||
      llvm::any_of(getSources(), [&](int32_t s) {
        return s < 0 || size_t(s) >= getDrivers().size();
      }))
    return emitOpError("invalid construction source map");
  for (auto driver : getDrivers())
    if (driver.getType() != getResult().getType())
      return emitOpError("construction driver changes the hardware type");
  return success();
}

LogicalResult SourceModuleOp::verifyRegions() {
  Block &body = getBody().front();
  if (body.empty() || !isa<SourceYieldOp>(body.back()))
    return emitOpError("body must end with ac.source.yield");
  return success();
}

ParseResult SourceModuleImportOp::parse(OpAsmParser &parser, OperationState &result) {
  StringAttr name;
  SmallVector<Type> inputTypes, resultTypes;
  // An import has no region, so its inputs print as bare types rather than
  // region arguments.
  if (parser.parseSymbolName(name, "sym_name", result.attributes) ||
      parser.parseLParen())
    return failure();
  if (!parser.parseOptionalRParen().succeeded() &&
      (parser.parseTypeList(inputTypes) || parser.parseRParen()))
    return failure();
  if (parser.parseArrowTypeList(resultTypes) ||
      parseModuleAttributes(parser, result.attributes))
    return failure();
  result.addAttribute("function_type",
                      TypeAttr::get(parser.getBuilder().getFunctionType(
                          inputTypes, resultTypes)));
  return success();
}

void SourceModuleImportOp::print(OpAsmPrinter &printer) {
  printer << ' ';
  printer.printSymbolName(getSymName());
  printer << '(';
  auto arguments = getFunctionType().getInputs();
  llvm::interleaveComma(arguments, printer,
                        [&](Type type) { printer.printType(type); });
  printer << ") -> (";
  llvm::interleaveComma(getFunctionType().getResults(), printer,
                        [&](Type type) { printer.printType(type); });
  printer << ')';
  printer.printOptionalAttrDictWithKeyword(
      (*this)->getAttrs(), {"sym_name", "function_type"});
}

static LogicalResult verifyMethodArgumentNames(Operation *op, Attribute raw,
                                               FunctionType type) {
  auto names = dyn_cast_or_null<ArrayAttr>(raw);
  if (!names || names.size() != type.getNumInputs())
    return op->emitOpError("Method argument names must match its signature");
  llvm::StringSet<> seen;
  for (Attribute argument : names) {
    auto name = dyn_cast<StringAttr>(argument);
    if (!name)
      return op->emitOpError("Method argument names must be strings");
    if (failed(ac::detail::verifyPythonAstIdentifier(
            name.getValue(), true, [&] { return op->emitOpError(); })))
      return failure();
    if (!seen.insert(name.getValue()).second)
      return op->emitOpError("Method argument names must be unique");
  }
  return success();
}

LogicalResult SourceModuleImportOp::verify() {
  if (!isa<mlir::ModuleOp>((*this)->getParentOp()))
    return emitOpError("requires unit placement");
  if (getKind() != "pure" && getKind() != "clocked")
    return emitOpError("kind must be pure or clocked");
  FunctionType signature = getFunctionType();
  if (failed(verifyModuleReturnForm(getOperation(), signature)))
    return failure();
  if (auto rootKind = getRootKindAttr()) {
    if (rootKind.getValue() != "system")
      return emitOpError("interface root_kind must be system when present");
    if (signature.getNumInputs() || signature.getNumResults() ||
        (getParametersAttr() && !getParametersAttr().empty()))
      return emitOpError("a System declaration takes no inputs, outputs or parameters");
  }
  if (getInputNames().size() != signature.getNumInputs() ||
      getOutputNames().size() != signature.getNumResults())
    return emitOpError("port name counts must match the function signature");
  if (failed(verifyResultKinds(*this, getArgumentKindsAttr(), getInputNames(),
                               signature.getInputs(), "argument_kinds", "argument")) ||
      failed(verifyResultKinds(*this, getResultKindsAttr(), getOutputNames(),
                               signature.getResults())))
    return failure();
  if (auto parameters = getParametersAttr()) {
    llvm::StringSet<> names;
    for (Attribute raw : parameters) {
      auto parameter = dyn_cast<DictionaryAttr>(raw);
      auto name = parameter ? parameter.getAs<StringAttr>("name") : StringAttr();
      auto type = parameter ? parameter.getAs<TypeAttr>("type") : TypeAttr();
      if (!name || name.getValue().empty() || !names.insert(name.getValue()).second ||
          !type || !isa<ac::MathIntType>(type.getValue()))
        return emitOpError("parameters must declare unique named Integers");
      if (auto value = parameter.get("default");
          value && !isa<ac::StaticExprAttr>(value))
        return emitOpError("Integer parameter defaults must be static expressions");
    }
  }
  for (Attribute raw : getMethods()) {
    auto method = dyn_cast<DictionaryAttr>(raw);
    if (!method)
      return emitOpError("methods entries must be dictionaries");
    auto name = method.getAs<StringAttr>("name");
    auto type = method.getAs<TypeAttr>("type");
    auto argumentNames = method.getAs<ArrayAttr>("argument_names");
    auto guard = method.getAs<BoolAttr>("guard");
    if (!name || name.getValue().empty() || !type ||
        !isa<FunctionType>(type.getValue()) || !argumentNames || !guard)
      return emitOpError("methods entries need name, function type, "
                         "argument_names and guard");
    auto methodType = cast<FunctionType>(type.getValue());
    if (failed(verifyMethodArgumentNames(getOperation(), argumentNames,
                                         methodType)))
      return failure();
    if (failed(verifyMethodValueKinds(getOperation(), method.get("argument_kinds"),
                                      methodType.getInputs(), "argument_kinds", "argument")) ||
        failed(verifyMethodValueKinds(getOperation(), method.get("result_kinds"),
                                      methodType.getResults(), "result_kinds", "result")))
      return failure();
  }
  return success();
}

ParseResult SourceStateOp::parse(OpAsmParser &parser, OperationState &result) {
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

void SourceStateOp::print(OpAsmPrinter &printer) {
  printer << ' ';
  printer.printSymbolName(getSymName());
  printer << " init " << getInitial();
  printer.printOptionalAttrDict((*this)->getAttrs(), {"sym_name"});
  printer << " : " << getInitial().getType();
}

LogicalResult SourceStateOp::verify() {
  if (failed(verifyModuleDeclaration(getOperation())))
    return failure();
  if (auto sourceKind = getSourceKindAttr())
    if (sourceKind.getValue() != "nominal" && sourceKind.getValue() != "table")
      return emitOpError("source_kind must be nominal or table");
  if (getHandle().getType() !=
      ac::StateType::get(getContext(), getInitial().getType()))
    return emitOpError("handle type must be !ac.state<type(initial)>");
  return verifyUniqueDeclaration(getOperation());
}

void SourceStateOp::getEffects(
    llvm::SmallVectorImpl<MemoryEffects::EffectInstance> &effects) {
  effects.emplace_back(MemoryEffects::Allocate::get(),
                       ac::SourceStateResource::get());
  effects.emplace_back(MemoryEffects::Read::get(),
                       ac::SourceStateResource::get());
}

ParseResult SourceQueueOp::parse(OpAsmParser &parser, OperationState &result) {
  StringAttr name;
  TypeAttr element;
  IntegerAttr depth, latency;
  StringAttr policy;
  auto &builder = parser.getBuilder();
  if (parser.parseSymbolName(name, "sym_name", result.attributes) ||
      parser.parseKeyword("element") ||
      parser.parseAttribute(element, "element", result.attributes) ||
      parser.parseKeyword("depth") ||
      parser.parseAttribute(depth, "depth", result.attributes) ||
      parser.parseKeyword("latency") ||
      parser.parseAttribute(latency, "latency", result.attributes) ||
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

void SourceQueueOp::print(OpAsmPrinter &printer) {
  printer << ' ';
  printer.printSymbolName(getSymName());
  printer << " element ";
  printer.printAttributeWithoutType(getElementAttr());
  auto printSize = [&](Attribute size) {
    auto type = cast<IntegerType>(cast<IntegerAttr>(size).getType());
    if (type.isUnsigned())
      printer.printAttribute(size);
    else
      printer.printAttributeWithoutType(size);
  };
  printer << " depth ";
  printSize(getDepthAttr());
  printer << " latency ";
  printSize(getLatencyAttr());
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

LogicalResult SourceQueueOp::verify() {
  if (failed(verifyModuleDeclaration(getOperation())))
    return failure();
  if (!ac::detail::isPositiveQueueSize(cast<IntegerAttr>(getDepthAttr())))
    return emitOpError("depth must be positive and fit u64");
  if (!ac::detail::isPositiveQueueSize(cast<IntegerAttr>(getLatencyAttr())))
    return emitOpError("latency must be positive and fit u64");
  if (auto marker = (*this)->getAttr("ac.async_fifo")) {
    auto depth = cast<IntegerAttr>(getDepthAttr()).getValue();
    if (!isa<UnitAttr>(marker) ||
        !(*this)->getParentOp()->hasAttr("ac.clock_rates") || depth == 1 ||
        !depth.isPowerOf2() || cast<IntegerAttr>(getLatencyAttr()).getValue() != 1 ||
        getPolicy() != "local_occupancy" || getInValid() || getInData() ||
        getOutReady())
      return emitOpError("AsyncFIFO requires a System allocation with "
                         "power-of-two depth >= 2 and no raw pins");
  }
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

void SourceQueueOp::getEffects(
    llvm::SmallVectorImpl<MemoryEffects::EffectInstance> &effects) {
  effects.emplace_back(MemoryEffects::Allocate::get());
}

ParseResult SourceMemoryOp::parse(OpAsmParser &parser, OperationState &result) {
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

void SourceMemoryOp::print(OpAsmPrinter &printer) {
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

LogicalResult SourceMemoryOp::verify() {
  if (failed(verifyModuleDeclaration(getOperation())))
    return failure();
  StringRef kind = getKind();
  if (kind != "sync_mem" && kind != "sync_mem_dp" && kind != "byte_mem")
    return emitOpError("kind must be sync_mem, sync_mem_dp or byte_mem");
  if (auto access = getAccessAttr(); access && access.getValue() != "raw")
    return emitOpError("explicit access must be raw");
  if (getHandle().getType() !=
      ac::PrimitiveType::get(getContext(), getElement()))
    return emitOpError("handle type must be !ac.primitive<element>");
  return verifyUniqueDeclaration(getOperation());
}

void SourceMemoryOp::getEffects(
    llvm::SmallVectorImpl<MemoryEffects::EffectInstance> &effects) {
  effects.emplace_back(MemoryEffects::Allocate::get());
}

ParseResult SourceInstanceOp::parse(OpAsmParser &parser, OperationState &result) {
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

void SourceInstanceOp::print(OpAsmPrinter &printer) {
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

LogicalResult SourceInstanceOp::verify() {
  if (failed(verifyModuleDeclaration(getOperation())))
    return failure();
  for (Value param : getParams()) {
    if (isa<ac::ModuleRefType>(param.getType()))
      continue;
    auto queue = param.getDefiningOp<SourceQueueOp>();
    if (!queue || !queue->hasAttr("ac.async_fifo"))
      return emitOpError("instance parameters require Module references or AsyncFIFO handles");
  }
  if (auto integerActuals = getIntegerActualsAttr()) {
    if (llvm::any_of(integerActuals, [](Attribute actual) {
          return !isa<ac::StaticExprAttr>(actual);
        }))
      return emitOpError("integer_actuals must contain static expressions");
    if (failed(ac::detail::verifyHardwareAttributeScope(integerActuals,
                                                       (*this)->getParentOp())))
      return failure();
  }
  if (getHandle().getType() != ac::ModuleRefType::get(getContext(), getCalleeAttr()))
    return emitOpError("handle type must be !ac.module_ref<@callee>");
  return verifyUniqueDeclaration(getOperation());
}

ParseResult SourceCallOp::parse(OpAsmParser &parser, OperationState &result) {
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

void SourceCallOp::print(OpAsmPrinter &printer) {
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

LogicalResult SourceExplicitMemoryOp::verify() {
  if (!isa_and_nonnull<SourceModuleOp>((*this)->getParentOp()) ||
      getInstanceName().empty())
    return emitOpError("requires a named allocation in the module graph");
  return ac::detail::verifyOccurrence(getOccurrence(),
                                     [&] { return emitOpError(); });
}

LogicalResult SourceRegisterOp::verify() {
  if (!isa_and_nonnull<SourceModuleOp>((*this)->getParentOp()) ||
      getInstanceName().empty())
    return emitOpError("requires a named allocation in the module graph");
  return ac::detail::verifyOccurrence(getOccurrence(),
                                     [&] { return emitOpError(); });
}

LogicalResult SourceCallOp::verify() {
  if (!isValueOwner((*this)->getParentOp()))
    return emitOpError("requires a module graph or ordered body");
  if (isInGuardRegion(getOperation()))
    return emitOpError("calls are forbidden in guards");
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
    bool memory = hasReceiver && isa<ac::PrimitiveType>(getReceiver().getType());
    if (!memory || !interface ||
        (interface.getValue() != "request" && interface.getValue() != "result") ||
        getPortAttr().getInt() < 0)
      return emitOpError("port requires a nonnegative synchronous Memory read-port index");
  }
  if (self) {
    if (!isOrderedOwner((*this)->getParentOp()))
      return emitOpError("self method calls require an ordered body");
    auto module = (*this)->getParentOfType<SourceModuleOp>();
    if (!module)
      return emitOpError("self call requires an enclosing ac.source.module");
    SourceMethodOp method = findSourceMethod(module, interface);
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
    } else if (!isa<SourceModuleOp>((*this)->getParentOp())) {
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
    if (name == "raw") {
      auto allocation = getReceiver().getDefiningOp<SourceMemoryOp>();
      if (!isa<SourceModuleOp>((*this)->getParentOp()) || !allocation ||
          allocation->getBlock() != (*this)->getBlock() ||
          !allocation.getAccessAttr() || type.getInput(0) != receiverType)
        return emitOpError("raw Memory requires a local graph allocation");
      unsigned reads = allocation.getKind() == "sync_mem_dp" ? 2 : 1;
      unsigned write = allocation.getKind() == "byte_mem" ? 1 : 2 * reads;
      if (payloadInputs.size() != write + 4 || type.getNumResults() != reads ||
          payload(write + 2) != element ||
          !llvm::all_of(type.getResults(),
                        [&](Type resultType) { return resultType == element; }))
        return emitOpError("raw Memory pins and results must match its layout");
      return success();
    }
    if (!isOrderedOwner((*this)->getParentOp()))
      return emitOpError("Memory access requires an ordered body");
    if (name == "request") {
      if (payloadInputs.size() != 1 ||
          !isa<ac::BitsType>(payload(0)) || type.getNumResults() != 0)
        return emitOpError("request requires (address) -> ()");
    } else if (name == "write") {
      bool two = payloadInputs.size() == 2 &&
                 isa<ac::BitsType>(payload(0)) && payload(1) == element;
      bool three = payloadInputs.size() == 3 &&
                   isa<ac::BitsType>(payload(0)) && payload(1) == element &&
                   isa<ac::BitsType>(payload(2));
      if (type.getNumResults() != 0 || (!two && !three))
        return emitOpError("write requires (address, data) -> () or "
                           "(address, data, mask) -> ()");
    } else if (name == "result") {
      if (payloadInputs.size() != 0 || type.getNumResults() != 1 ||
          type.getResult(0) != element)
        return emitOpError("result requires () -> (element)");
    } else if (name == "read") {
      if (payloadInputs.size() != 1 || !isa<ac::BitsType>(payload(0)) ||
          type.getNumResults() != 1 || type.getResult(0) != element)
        return emitOpError("read requires (address) -> (element)");
    } else {
      return emitOpError() << "unknown memory interface " << name;
    }
    return success();
  }
  return emitOpError("receiver must be a module_ref, queue or memory handle");
}

void SourceCallOp::getEffects(
    llvm::SmallVectorImpl<MemoryEffects::EffectInstance> &effects) {
  // A call may touch state, resources, checks and observations. The unit
  // validator and the link stage resolve the actual receiver before
  // scheduling or emission.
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

LogicalResult SourceResultOp::verify() {
  Operation *owner = (*this)->getParentOp();
  if (!isa<SourceModuleOp>(owner))
    return emitOpError("requires direct ac.source.module placement");
  SourceRuleOp rule = findSourceRule(cast<SourceModuleOp>(owner), getRuleAttr());
  if (!rule)
    return emitOpError("requires a local autonomous Rule");
  int64_t ordinal = getOrdinalAttr().getInt();
  if (ordinal < 0 || uint64_t(ordinal) >= rule.getFunctionType().getNumResults())
    return emitOpError("result ordinal is outside the Rule signature");
  if (getValue().getType() != rule.getFunctionType().getResult(ordinal))
    return emitOpError("result type must match the Rule signature");
  return success();
}

ParseResult SourceLoadOp::parse(OpAsmParser &parser, OperationState &result) {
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
                            "load requires (state handle) -> (value)");
  if (parser.resolveOperand(state, type.getInput(0), result.operands) ||
      parser.resolveOperands(indices, indexTypes, parser.getCurrentLocation(),
                             result.operands))
    return failure();
  if (!fields.empty())
    result.addAttribute("fields", parser.getBuilder().getArrayAttr(fields));
  result.addTypes({type.getResult(0)});
  return success();
}

void SourceLoadOp::print(OpAsmPrinter &printer) {
  printer << ' ' << getState();
  printProjection(printer, getFieldsAttr(), getIndices());
  printer.printOptionalAttrDict((*this)->getAttrs(), {"fields"});
  printer << " : ";
  printer.printFunctionalType(llvm::SmallVector<Type, 1>{getState().getType()},
                              llvm::SmallVector<Type, 1>{getValue().getType()});
}

LogicalResult SourceLoadOp::verify() {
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
    return emitOpError("a whole-state load must have the state payload type");
  return success();
}

void SourceLoadOp::getEffects(
    llvm::SmallVectorImpl<MemoryEffects::EffectInstance> &effects) {
  effects.emplace_back(MemoryEffects::Read::get(),
                       ac::SourceStateResource::get());
}

ParseResult SourceStoreOp::parse(OpAsmParser &parser, OperationState &result) {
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

void SourceStoreOp::print(OpAsmPrinter &printer) {
  printer << ' ' << getState();
  printProjection(printer, getFieldsAttr(), getIndices());
  printer << ", " << getValue();
  printer.printOptionalAttrDict((*this)->getAttrs(), {"fields"});
  printer << " : ";
  printer.printFunctionalType(
      llvm::SmallVector<Type, 3>{getState().getType(), getValue().getType()},
      llvm::ArrayRef<Type>());
}

LogicalResult SourceStoreOp::verify() {
  if (!isOrderedOwner((*this)->getParentOp()))
    return emitOpError("requires an ordered Rule, Method, If, Match or Loop body");
  if (isInGuardRegion(getOperation()))
    return emitOpError("state stores are forbidden in guards");
  if (auto fields = getRowFieldsAttr())
    if (getIndices().size() != 1 || fields.empty() ||
        llvm::any_of(fields, [](Attribute field) {
          return cast<StringAttr>(field).getValue().empty();
        }))
      return emitOpError("row fields require one index and nonempty names");
  if (auto fields = getFieldsAttr())
    if (fields.empty() || llvm::any_of(fields, [](Attribute field) {
          return cast<StringAttr>(field).getValue().empty();
        }))
      return emitOpError("field path must contain nonempty names");
  Type payload = getState().getType().getPayload();
  if (getFieldsAttr() == nullptr && getIndices().empty() &&
      getValue().getType() != payload)
    return emitOpError("a whole-state store must have the state payload type");
  return success();
}

void SourceStoreOp::getEffects(
    llvm::SmallVectorImpl<MemoryEffects::EffectInstance> &effects) {
  effects.emplace_back(MemoryEffects::Write::get(),
                       ac::SourceStateResource::get());
}

ParseResult SourceStructSetOp::parse(OpAsmParser &parser, OperationState &result) {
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

void SourceStructSetOp::print(OpAsmPrinter &printer) {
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

LogicalResult SourceStructSetOp::verify() {
  if (getFields().empty() || llvm::any_of(getFields(), [](Attribute field) {
        return cast<StringAttr>(field).getValue().empty();
      }))
    return emitOpError("field path must contain nonempty names");
  if (getResult().getType() != getRecord().getType())
    return emitOpError("result type must equal the record type");
  return success();
}

ParseResult SourceTableSetOp::parse(OpAsmParser &parser, OperationState &result) {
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

void SourceTableSetOp::print(OpAsmPrinter &printer) {
  printer << ' ' << getTable();
  for (Value index : getIndices())
    printer << '[' << index << ']';
  printer << ", " << getValue();
  printer.printOptionalAttrDict((*this)->getAttrs());
  printer << " : ";
  llvm::SmallVector<Type, 5> inputs{getTable().getType()};
  for (Value index : getIndices())
    inputs.push_back(index.getType());
  inputs.push_back(getValue().getType());
  printer.printFunctionalType(inputs, llvm::SmallVector<Type, 1>{getResult().getType()});
}

LogicalResult SourceTableSetOp::verify() {
  auto tableType = getTable().getType();
  if (getIndices().size() != tableType.getShape().size())
    return emitOpError("index count must equal the table rank");
  if (auto fields = getRowFieldsAttr()) {
    if (getIndices().size() != 1 || !isa<ac::StructType>(tableType.getElementType()) ||
        fields.empty() || llvm::any_of(fields, [](Attribute field) {
          return cast<StringAttr>(field).getValue().empty();
        }))
      return emitOpError("row fields require a rank-one Struct table and nonempty names");
  } else if (getValue().getType() != tableType.getElementType()) {
    return emitOpError("value type must equal the table element type");
  }
  if (getResult().getType() != tableType)
    return emitOpError("result type must equal the table type");
  return success();
}

ParseResult SourceIfOp::parse(OpAsmParser &parser, OperationState &result) {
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

void SourceIfOp::print(OpAsmPrinter &printer) {
  printer << ' ' << getPredicate();
  printer.printOptionalAttrDict((*this)->getAttrs());
  printer << " : " << getPredicate().getType() << " -> (";
  llvm::interleaveComma(getResultTypes(), printer);
  printer << ") ";
  printer.printRegion(getThenBody(), false, true);
  printer << " else ";
  printer.printRegion(getElseBody(), false, true);
}

LogicalResult SourceIfOp::verify() {
  if (!isOrderedOwner((*this)->getParentOp()) &&
      !isa<mlir::func::FuncOp>((*this)->getParentOp()))
    return emitOpError("requires an ordered body or pure helper");
  if (isInGuardRegion(getOperation()))
    return emitOpError("control flow is forbidden in guards");
  for (Region *arm : {&getThenBody(), &getElseBody()})
    if (!arm->hasOneBlock() || arm->front().getNumArguments() != 0)
      return emitOpError("each arm requires one block without arguments");
  return success();
}

LogicalResult SourceIfOp::verifyRegions() {
  if (failed(verifyOrderedTerminator(*this, getThenBody())))
    return failure();
  return verifyOrderedTerminator(*this, getElseBody());
}

ParseResult SourceMatchOp::parse(OpAsmParser &parser, OperationState &result) {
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
                            "match requires at least one case");
  if (parser.parseKeyword("default") || parser.parseRegion(defaultRegion))
    return failure();
  for (auto &caseRegion : caseRegions)
    result.addRegion(std::move(caseRegion));
  result.addAttribute("case_counts", builder.getDenseI32ArrayAttr(counts));
  result.addAttribute("keys", builder.getDenseI64ArrayAttr(keys));
  return success();
}

void SourceMatchOp::print(OpAsmPrinter &printer) {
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

LogicalResult SourceMatchOp::verify() {
  if (!isOrderedOwner((*this)->getParentOp()))
    return emitOpError("requires an ordered body");
  if (isInGuardRegion(getOperation()))
    return emitOpError("control flow is forbidden in guards");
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

LogicalResult SourceMatchOp::verifyRegions() {
  for (Region &region : getCaseRegions())
    if (failed(verifyOrderedTerminator(*this, region)))
      return failure();
  return verifyOrderedTerminator(*this, getDefaultRegion());
}

ParseResult SourceLoopOp::parse(OpAsmParser &parser, OperationState &result) {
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

void SourceLoopOp::print(OpAsmPrinter &printer) {
  printer << " range ";
  printer.printAttributeWithoutType(getTripCountAttr());
  printer << " init(" << getInitial() << ')';
  printer.printOptionalAttrDict((*this)->getAttrs(), {"trip_count"});
  printer << " : ";
  printer.printFunctionalType(getInitial().getTypes(), getResultTypes());
  printer << ' ';
  printer.printRegion(getBody(), true, true);
}

LogicalResult SourceLoopOp::verify() {
  if (!isValueOwner((*this)->getParentOp()) &&
      !isa<func::FuncOp>((*this)->getParentOp()))
    return emitOpError("requires a value or ordered body");
  if (isInGuardRegion(getOperation()))
    return emitOpError("loops are forbidden in guards");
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

LogicalResult SourceLoopOp::verifyRegions() {
  auto &body = getBody().front();
  if (body.empty() || !isa<SourceStepOp>(body.back()))
    return emitOpError("body must end with ac.source.step");
  return success();
}

ParseResult SourceStepOp::parse(OpAsmParser &parser, OperationState &result) {
  return acir::detail::parseLoopStep(parser, result);
}

void SourceStepOp::print(OpAsmPrinter &printer) {
  acir::detail::printLoopStep(printer, getOperation(), getValues(), getBreakIf());
}

LogicalResult SourceStepOp::verify() {
  auto loop = dyn_cast<SourceLoopOp>((*this)->getParentOp());
  if (!loop || &(*this)->getBlock()->back() != getOperation())
    return emitOpError("must terminate a ac.source.loop body");
  if (!llvm::equal(getValues().getTypes(), loop.getInitial().getTypes()))
    return emitOpError("values must exactly match loop carried types");
  if (getBreakIf() && !isa<ac::BitsType>(getBreakIf().getType()))
    return emitOpError("break_if requires a Bits predicate");
  return success();
}

LogicalResult SourceOrdinalOp::verify() {
  auto argument = dyn_cast<BlockArgument>(getOrdinal());
  if (!isa<SourceLoopOp>((*this)->getParentOp()) || !argument ||
      argument.getOwner() != (*this)->getBlock() || argument.getArgNumber() != 0)
    return emitOpError("requires the enclosing loop's ordinal argument");
  return success();
}

LogicalResult SourceGuardOp::verify() {
  if (!orderedStatementOwner(getOperation()))
    return emitOpError("requires a Rule or Method body");
  if (isInGuardRegion(getOperation()))
    return emitOpError("guard statements are forbidden in guard regions");
  return success();
}

void SourceGuardOp::getEffects(
    llvm::SmallVectorImpl<MemoryEffects::EffectInstance> &effects) {
  // Guard controls whether the enclosing transaction continues. It records no
  // check event, but generic transforms must not erase or freely reorder it.
  effects.emplace_back(MemoryEffects::Write::get());
}

ParseResult SourceEffectOp::parse(OpAsmParser &parser, OperationState &result) {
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

void SourceEffectOp::print(OpAsmPrinter &printer) {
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

LogicalResult SourceEffectOp::verify() {
  if (!orderedStatementOwner(getOperation()))
    return emitOpError("effect requires a Rule or Method body");
  if (isInGuardRegion(getOperation()))
    return emitOpError("effects are forbidden in guards");
  if ((*this)->hasAttr("logical_owner"))
    return emitOpError("logical owner is assigned by transaction closure");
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

void SourceEffectOp::getEffects(
    llvm::SmallVectorImpl<MemoryEffects::EffectInstance> &effects) {
  SideEffects::Resource *resource = getKind() == "assert"
      ? static_cast<SideEffects::Resource *>(ac::SourceCheckResource::get())
      : ac::SourceObservationResource::get();
  effects.emplace_back(MemoryEffects::Write::get(), resource);
}

LogicalResult SourceYieldOp::verify() {
  auto *owner = (*this)->getParentOp();
  Region *parentRegion = getOperation()->getParentRegion();
  // A yield terminating an optional guard region returns the single guard
  // bit instead of the callable's results.
  auto checkGuardYield = [&]() -> LogicalResult {
    if (getValues().size() != 1 || !isa<ac::BitsType>(getValues().front().getType()))
      return emitOpError("a guard region must yield exactly one Bits predicate");
    return success();
  };
  if (auto rule = dyn_cast<SourceRuleOp>(owner)) {
    if (parentRegion != &rule.getBody())
      return checkGuardYield();
  } else if (auto method = dyn_cast<SourceMethodOp>(owner)) {
    if (parentRegion != &method.getBody())
      return checkGuardYield();
  } else if (!isValueOwner(owner) || isa<SourceLoopOp>(owner)) {
    return emitOpError("requires a module graph or ordered body ending with yield");
  }
  if (&(*this)->getBlock()->back() != getOperation())
    return emitOpError("must terminate its body");
  if (auto branch = dyn_cast<SourceIfOp>(owner)) {
    if (!llvm::equal(getValues().getTypes(), branch.getResultTypes()))
      return emitOpError("values must match the conditional results");
    return success();
  }
  if (auto dispatch = dyn_cast<SourceMatchOp>(owner)) {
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

ParseResult SourceRuleOp::parse(OpAsmParser &parser, OperationState &result) {
  StringAttr name;
  SmallVector<OpAsmParser::Argument> captureArguments;
  SmallVector<Type> resultTypes;
  if (parser.parseSymbolName(name, "sym_name", result.attributes))
    return failure();
  if (parser.parseCommaSeparatedList(OpAsmParser::Delimiter::Paren, [&]() {
        return parser.emitError(parser.getCurrentLocation(),
                                "rules take captures only, no explicit arguments");
      }))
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
  if (parser.parseOptionalAttrDictWithKeyword(result.attributes))
    return failure();
  // The guard region is declared after the body region, so parse it into a
  // scratch region and append it behind the body only when written. Its entry
  // arguments are the same captures as the body.
  std::unique_ptr<Region> guardRegion;
  if (succeeded(parser.parseOptionalKeyword("guard"))) {
    guardRegion = std::make_unique<Region>();
    if (parser.parseRegion(*guardRegion, captureArguments,
                           /*enableNameShadowing=*/true))
      return failure();
  }
  if (parser.parseArrowTypeList(resultTypes))
    return failure();
  SmallVector<Type> captureTypes;
  for (const auto &argument : captureArguments)
    captureTypes.push_back(argument.type);
  result.addAttribute("function_type",
                      TypeAttr::get(parser.getBuilder().getFunctionType(
                          captureTypes, resultTypes)));
  Region &body = *result.addRegion();
  if (parser.parseRegion(body, captureArguments,
                         /*enableNameShadowing=*/true))
    return failure();
  if (guardRegion)
    result.addRegion(std::move(guardRegion));
  return success();
}

void SourceRuleOp::print(OpAsmPrinter &printer) {
  printer << ' ';
  printer.printSymbolName(getSymName());
  printer << '(' << ')';
  auto blockArguments = getBody().front().getArguments();
  if (!getCaptures().empty()) {
    printer << '[';
    llvm::interleaveComma(
        llvm::zip_equal(blockArguments.take_front(getCaptures().size()),
                        getCaptures()),
        printer, [&](auto pair) {
          printCaptureBinding(printer, std::get<0>(pair), std::get<1>(pair));
        });
    printer << ']';
  }
  NamedAttrList attributes((*this)->getAttrs());
  attributes.erase("sym_name");
  attributes.erase("function_type");
  printer.printOptionalAttrDictWithKeyword(attributes.getAttrs());
  if (!getGuard().empty()) {
    printer << " guard ";
    printer.printRegion(getGuard().front(), /*printEntryBlockArgs=*/false,
                        /*printBlockTerminators=*/true);
  }
  printer << " -> (";
  llvm::interleaveComma(getFunctionType().getResults(), printer,
                        [&](Type type) { printer.printType(type); });
  printer << ')';
  printer << ' ';
  printer.printRegion(getBody(), /*printEntryBlockArgs=*/false,
                      /*printBlockTerminators=*/true);
}

LogicalResult SourceRuleOp::verify() {
  if (!llvm::equal(getCaptures().getTypes(), getFunctionType().getInputs()))
    return emitOpError("capture types must match the Rule inputs");
  if (llvm::any_of(getCaptures(), [&](Value capture) {
        return capture.getParentBlock() != (*this)->getBlock();
      }))
    return emitOpError("captures must be values in the owning Module graph");
  if (!isa<SourceModuleOp>((*this)->getParentOp()))
    return emitOpError("requires direct ac.source.module placement");
  if (!getBody().hasOneBlock())
    return emitOpError("requires one ordered body block");
  if (!llvm::equal(getBody().front().getArgumentTypes(),
                   getFunctionType().getInputs()))
    return emitOpError("body arguments must match the Rule captures");
  if (auto templateAttr =
          (*this)->getAttrOfType<DictionaryAttr>("template")) {
    if (!templateAttr.getAs<StringAttr>("callee") ||
        !templateAttr.getAs<DictionaryAttr>("site"))
      return emitOpError("template needs callee and site");
  }
  return success();
}

LogicalResult SourceRuleOp::verifyRegions() {
  if (!getGuard().empty()) {
    Region &guard = getGuard().front();
    if (!guard.hasOneBlock() ||
        !llvm::equal(guard.front().getArgumentTypes(),
                     getBody().front().getArgumentTypes()))
      return emitOpError("guard entry arguments must match the body");
    if (failed(verifyOrderedTerminator(*this, guard)))
      return failure();
  }
  return verifyOrderedTerminator(*this, getBody());
}

ParseResult SourceMethodOp::parse(OpAsmParser &parser, OperationState &result) {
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
  if (parser.parseOptionalAttrDictWithKeyword(result.attributes))
    return failure();
  SmallVector<OpAsmParser::Argument> blockArguments(arguments);
  blockArguments.append(captureArguments.begin(), captureArguments.end());
  std::unique_ptr<Region> guardRegion;
  if (succeeded(parser.parseOptionalKeyword("guard"))) {
    guardRegion = std::make_unique<Region>();
    if (parser.parseRegion(*guardRegion, blockArguments,
                           /*enableNameShadowing=*/true))
      return failure();
  }
  if (parser.parseArrowTypeList(resultTypes))
    return failure();
  SmallVector<Type> inputs;
  for (const auto &argument : arguments)
    inputs.push_back(argument.type);
  result.addAttribute("function_type",
                      TypeAttr::get(parser.getBuilder().getFunctionType(
                          inputs, resultTypes)));
  Region &body = *result.addRegion();
  if (parser.parseRegion(body, blockArguments,
                         /*enableNameShadowing=*/true))
    return failure();
  if (guardRegion)
    result.addRegion(std::move(guardRegion));
  return success();
}

void SourceMethodOp::print(OpAsmPrinter &printer) {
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
        llvm::zip_equal(
            blockArguments.slice(explicitCount, getCaptures().size()),
            getCaptures()),
        printer, [&](auto pair) {
          printCaptureBinding(printer, std::get<0>(pair), std::get<1>(pair));
        });
    printer << ']';
  }
  printer.printOptionalAttrDictWithKeyword(
      (*this)->getAttrs(), {"sym_name", "function_type"});
  if (!getGuard().empty()) {
    printer << " guard ";
    printer.printRegion(getGuard().front(), /*printEntryBlockArgs=*/false,
                        /*printBlockTerminators=*/true);
  }
  printer << " -> (";
  llvm::interleaveComma(getFunctionType().getResults(), printer,
                        [&](Type type) { printer.printType(type); });
  printer << ')';
  printer << ' ';
  printer.printRegion(getBody(), /*printEntryBlockArgs=*/false,
                      /*printBlockTerminators=*/true);
}

LogicalResult SourceMethodOp::verify() {
  if (!isa<SourceModuleOp>((*this)->getParentOp()))
    return emitOpError("requires direct ac.source.module placement");
  if ((*this)->hasAttr("ac.after") || (*this)->hasAttr("ac.callable_after"))
    return emitOpError("Method ordering is determined by the calling Rule");
  FunctionType signature = getFunctionType();
  if (Attribute names = (*this)->getAttr("argument_names");
      names && failed(verifyMethodArgumentNames(getOperation(), names, signature)))
    return failure();
  if (failed(verifyMethodValueKinds(getOperation(), (*this)->getAttr("argument_kinds"),
                                    signature.getInputs(), "argument_kinds", "argument")) ||
      failed(verifyMethodValueKinds(getOperation(), (*this)->getAttr("result_kinds"),
                                    signature.getResults(), "result_kinds", "result")))
    return failure();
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

LogicalResult SourceMethodOp::verifyRegions() {
  if (!getGuard().empty()) {
    Region &guard = getGuard().front();
    if (!guard.hasOneBlock() ||
        !llvm::equal(guard.front().getArgumentTypes(),
                     getBody().front().getArgumentTypes()))
      return emitOpError("guard entry arguments must match the body");
    if (failed(verifyOrderedTerminator(*this, guard)))
      return failure();
  }
  return verifyOrderedTerminator(*this, getBody());
}

} // namespace acir::ac
