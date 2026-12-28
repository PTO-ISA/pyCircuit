#include "pycircuit/Dialect/GFIR/GFIROps.h"
#include "pycircuit/Dialect/GFIR/GFIRDialect.h"
#include "Dialect/ACIR/ACIRSourceContracts.h"
#include "Dialect/ACIR/SourceProvenance.h"
#include "pycircuit/Dialect/ACIR/SourceEffects.h"
#include "IR/LoopStepAssembly.h"
#include "IR/StateDeclarationContracts.h"
#include "mlir/IR/BuiltinOps.h"
#include "mlir/IR/OpImplementation.h"
#include "mlir/IR/SymbolTable.h"
#include "llvm/ADT/DenseSet.h"
#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/StringSet.h"
#include "llvm/Support/MathExtras.h"

using namespace mlir;

namespace acir::gfir {

namespace {

bool isOrderedOwner(Operation *op) {
  return isa<RuleOp, MethodOp, IfOp, LoopOp>(op);
}

bool isValueOwner(Operation *op) {
  return isa<ModuleOp>(op) || isOrderedOwner(op);
}

// Module references and receiver-local Method captures require a hierarchy
// package so consumers can bind them to actual instances.
bool carriesHierarchy(Operation *op) {
  return op->getParentOfType<mlir::ModuleOp>()->hasAttr("gfir.hierarchy");
}

ParseResult parseOrderedCallable(OpAsmParser &parser, OperationState &result,
                                 bool isRule) {
  StringAttr name;
  SmallVector<OpAsmParser::Argument> arguments;
  SmallVector<Type> resultTypes;
  if (parser.parseSymbolName(name, "sym_name", result.attributes))
    return failure();
  auto parseCapture = [&]() -> ParseResult {
    OpAsmParser::Argument argument;
    OpAsmParser::UnresolvedOperand capture;
    if (parser.parseArgument(argument) || parser.parseEqual() ||
        parser.parseOperand(capture) || parser.parseColonType(argument.type) ||
        parser.resolveOperand(capture, argument.type, result.operands))
      return failure();
    arguments.push_back(argument);
    return success();
  };
  if (isRule) {
    if (parser.parseCommaSeparatedList(OpAsmParser::Delimiter::Paren, parseCapture))
      return failure();
  } else if (parser.parseArgumentList(arguments, OpAsmParser::Delimiter::Paren,
                                      /*allowType=*/true)) {
    return failure();
  }
  // A Rule's inputs are its captures. Method captures occupy a separate
  // suffix of the body arguments, outside the call signature.
  SmallVector<Type> inputs;
  for (const auto &argument : arguments)
    inputs.push_back(argument.type);
  if (!isRule && succeeded(parser.parseOptionalLSquare()) &&
      (parser.parseCommaSeparatedList(OpAsmParser::Delimiter::None, parseCapture) ||
       parser.parseRSquare()))
    return failure();
  if (parser.parseArrowTypeList(resultTypes) ||
      parser.parseOptionalAttrDictWithKeyword(result.attributes))
    return failure();
  result.addAttribute("function_type", TypeAttr::get(
      parser.getBuilder().getFunctionType(inputs, resultTypes)));
  return parser.parseRegion(*result.addRegion(), arguments,
                            /*enableNameShadowing=*/true);
}

void printOrderedCallable(OpAsmPrinter &printer, Operation *op,
                          StringRef name, FunctionType type, Region &body) {
  printer << ' ';
  printer.printSymbolName(name);
  printer << '(';
  auto printCaptures = [&](auto arguments) {
    llvm::interleaveComma(llvm::zip_equal(arguments, op->getOperands()), printer,
                          [&](auto pair) {
                            auto [arg, value] = pair;
                            printer.printOperand(arg);
                            printer << " = ";
                            printer.printOperand(value);
                            printer << " : " << arg.getType();
                          });
  };
  if (auto method = dyn_cast<MethodOp>(op)) {
    llvm::interleaveComma(method.getExplicitArguments(), printer,
                          [&](BlockArgument arg) { printer.printRegionArgument(arg); });
    printer << ')';
    if (!method.getCaptures().empty()) {
      printer << '[';
      printCaptures(method.getCaptureArguments());
      printer << ']';
    }
  } else {
    printCaptures(body.front().getArguments());
    printer << ')';
  }
  printer << " -> (";
  llvm::interleaveComma(type.getResults(), printer,
                        [&](Type result) { printer.printType(result); });
  printer << ')';
  printer.printOptionalAttrDictWithKeyword(
      op->getAttrs(), {"sym_name", "function_type"});
  printer << ' ';
  printer.printRegion(body, /*printEntryBlockArgs=*/false,
                      /*printBlockTerminators=*/true);
}

LogicalResult verifyOrderedCallable(Operation *op, FunctionType type,
                                    Region &body) {
  if (!isa<ModuleOp>(op->getParentOp()))
    return op->emitOpError("requires direct gfir.module placement");
  if (!body.hasOneBlock())
    return op->emitOpError("requires one ordered body block");
  auto args = body.front().getArguments();
  if (auto method = dyn_cast<MethodOp>(op)) {
    if (!method.getCaptures().empty() && !carriesHierarchy(op))
      return op->emitOpError("Method captures require the gfir.hierarchy package flag");
    if (args.size() != type.getNumInputs() + method.getCaptures().size() ||
        !llvm::equal(llvm::map_range(method.getCaptureArguments(),
                                     [](BlockArgument arg) { return arg.getType(); }),
                     method.getCaptures().getTypes()))
      return op->emitOpError("Method body must bind its captures after explicit arguments");
    args = method.getExplicitArguments();
  }
  if (!llvm::equal(llvm::map_range(args, [](BlockArgument arg) { return arg.getType(); }),
                   type.getInputs()))
    return op->emitOpError("body arguments must match the function inputs");
  if (llvm::any_of(op->getOperands(), [&](Value capture) {
        return capture.getParentBlock() != op->getBlock();
      }))
    return op->emitOpError("captures must be values in the owning Module graph");
  return success();
}

LogicalResult verifyOrderedTerminator(Operation *op, Region &body) {
  if (body.front().empty() || !isa<YieldOp>(body.front().back()))
    return op->emitOpError("ordered body must end with gfir.yield");
  return success();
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
      if (name.empty() || name.contains('\0') || !names.insert(name).second)
        return emitOpError("port names must be nonempty and unique");
    }
  if (auto formals = getRefFormalsAttr()) {
    if (!carriesHierarchy(*this))
      return emitOpError("ref_formals requires the gfir.hierarchy package flag");
    for (Attribute raw : formals) {
      auto formal = dyn_cast<DictionaryAttr>(raw);
      auto name = formal ? formal.getAs<StringAttr>("name") : StringAttr();
      auto target = formal ? formal.getAs<SymbolRefAttr>("target") : SymbolRefAttr();
      if (!formal || formal.size() != 2 || !name || name.getValue().empty() ||
          !target || !target.getNestedReferences().empty())
        return emitOpError(
            "ref_formals rows require a nonempty name and a definition symbol");
      // A formal is named beside the ports that forward its data.
      if (!names.insert(name.getValue()).second)
        return emitOpError(
            "reference formal names must differ from each other and from every port name");
    }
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

LogicalResult InstanceOp::verify() {
  if (!isa<ModuleOp>((*this)->getParentOp()))
    return emitOpError("requires direct gfir.module placement");
  if (auto actuals = getRefActualsAttr()) {
    if (!carriesHierarchy(*this))
      return emitOpError("ref_actuals requires the gfir.hierarchy package flag");
    llvm::StringSet<> bound;
    for (Attribute raw : actuals) {
      auto actual = dyn_cast<DictionaryAttr>(raw);
      auto formal = actual ? actual.getAs<StringAttr>("formal") : StringAttr();
      auto kind = actual ? actual.getAs<StringAttr>("kind") : StringAttr();
      auto symbol = actual ? actual.getAs<SymbolRefAttr>("symbol") : SymbolRefAttr();
      bool indexed = kind && kind.getValue() == "indexed_instance";
      if (!actual || actual.size() != (indexed ? 4u : 3u) || !formal || !kind || !symbol ||
          formal.getValue().empty() || !symbol.getNestedReferences().empty() ||
          (!indexed && kind.getValue() != "local_instance" &&
           kind.getValue() != "forwarded_formal"))
        return emitOpError("ref_actuals rows require a formal, kind local_instance, indexed_instance or "
                           "forwarded_formal, and a symbol");
      if (indexed) {
        auto indices = actual.getAs<ArrayAttr>("indices");
        if (!indices || indices.empty() || !llvm::all_of(indices, [](Attribute a) {
              auto i = dyn_cast<IntegerAttr>(a);
              return i && i.getType().isSignlessInteger(32) && i.getInt() >= 0;
            }))
          return emitOpError("indexed references require nonnegative i32 lane indices");
      }
      if (!bound.insert(formal.getValue()).second)
        return emitOpError("each reference formal takes exactly one actual");
    }
  }
  return success();
}

LogicalResult ExplicitMemoryOp::verify() {
  if (!isa_and_nonnull<ModuleOp>((*this)->getParentOp()) ||
      getInstanceName().empty())
    return emitOpError("requires a named allocation in the module graph");
  return ac::detail::verifyOccurrence(getOccurrence(),
                                     [&] { return emitOpError(); });
}

LogicalResult RegisterOp::verify() {
  if (!isa_and_nonnull<ModuleOp>((*this)->getParentOp()) ||
      getInstanceName().empty())
    return emitOpError("requires a named allocation in the module graph");
  return ac::detail::verifyOccurrence(getOccurrence(),
                                     [&] { return emitOpError(); });
}

LogicalResult AsyncRegOp::verify() {
  if (!isa_and_nonnull<ModuleOp>((*this)->getParentOp()) ||
      getInstanceName().empty())
    return emitOpError("requires a named allocation in the module graph");
  if (getSourceDomain().empty() || getTargetDomain().empty() ||
      getSourceDomain() == getTargetDomain() ||
      getSourceClock() == getTargetClock())
    return emitOpError("requires distinct source and target clock domains");
  if (getTargetEdge() != "posedge" && getTargetEdge() != "negedge")
    return emitOpError("requires an explicit target clock edge");
  if (getResetPolarity() != "high" && getResetPolarity() != "low")
    return emitOpError("requires an explicit reset polarity");
  for (Value pin : {getSourceClock(), getTargetClock(), getReset(), getInput(),
                    getOutput()})
    if (failed(ac::verifyLiteralControlWidth(getOperation(), pin, "CDC pin")))
      return failure();
  return ac::detail::verifyOccurrence(getOccurrence(),
                                     [&] { return emitOpError(); });
}

LogicalResult AsyncFifoOp::verify() {
  if (!isa_and_nonnull<ModuleOp>((*this)->getParentOp()) ||
      getInstanceName().empty())
    return emitOpError("requires a named allocation in the module graph");
  if (getWriteDomain().empty() || getReadDomain().empty() ||
      getWriteDomain() == getReadDomain() || getWriteClock() == getReadClock())
    return emitOpError("requires distinct write and read clock domains");
  if (getWriteReset() == getReadReset() &&
      getWriteResetPolarity() != getReadResetPolarity())
    return emitOpError("shared reset requires the same polarity on both endpoints");
  for (StringRef edge : {getWriteEdge(), getReadEdge()})
    if (edge != "posedge" && edge != "negedge")
      return emitOpError("requires explicit write and read edges");
  for (StringRef polarity : {getWriteResetPolarity(), getReadResetPolarity()})
    if (polarity != "high" && polarity != "low")
      return emitOpError("requires explicit write and read reset polarities");
  auto depth = getDepthAttr().getInt();
  if (depth < 2 || !llvm::isPowerOf2_64(depth))
    return emitOpError("depth must be a power of two at least two");
  for (Value pin : {getWriteClock(), getReadClock(), getWriteReset(),
                    getReadReset(), getPush(), getPop(), getWriteAvailable(),
                    getReadAvailable()})
    if (failed(ac::verifyLiteralControlWidth(getOperation(), pin, "CDC pin")))
      return failure();
  if (!ac::areEquivalentHardwareTypes(getHead().getType(), getInput().getType()))
    return emitOpError("head and input must have the same payload type");
  return ac::detail::verifyOccurrence(getOccurrence(),
                                     [&] { return emitOpError(); });
}

LogicalResult ClockSourceOp::verify() {
  auto owner = dyn_cast_or_null<ModuleOp>((*this)->getParentOp());
  if (!owner || getDomain().empty() || getSourceDomain().empty() ||
      getDomain() == getSourceDomain())
    return emitOpError("requires a Module and distinct nonempty domain names");
  for (Value pin : {getInput(), getResult()})
    if (failed(ac::verifyLiteralControlWidth(getOperation(), pin, "clock source pin")))
      return failure();
  if (!ac::areEquivalentHardwareTypes(getInput().getType(), getResult().getType()))
    return emitOpError("requires an identity one-bit payload");
  auto error = [&] { return emitOpError(); };
  if (failed(ac::detail::verifyOccurrence(getOccurrence(), error)))
    return failure();
  return ac::detail::verifyOriginDefinition(
      getOccurrence(), FlatSymbolRefAttr::get(owner.getSymNameAttr()),
      "clock source", error);
}

LogicalResult CallOp::verify() {
  if (!isValueOwner((*this)->getParentOp()))
    return emitOpError("requires a module graph or ordered body");
  if (auto reference = getRefReceiverAttr()) {
    if (!carriesHierarchy(*this))
      return emitOpError("ref_receiver requires the gfir.hierarchy package flag");
    if (getReceiverAttr() || !getInterfaceAttr() ||
        !isOrderedOwner((*this)->getParentOp()))
      return emitOpError("a module reference call is an ordered Method call "
                         "without a local receiver");
  }
  if (!getReceiverAttr() && !getInterfaceAttr())
    return emitOpError("self call requires a named interface");
  if (auto receiver = getReceiverAttr(); receiver && !receiver.getNestedReferences().empty() &&
      (!getInterfaceAttr() || !isOrderedOwner((*this)->getParentOp())))
    return emitOpError("an instance path requires an ordered Method call");
  if (getInterfaceAttr() && getInterfaceAttr().getValue().empty())
    return emitOpError("interface name must be nonempty");
  auto bindings = getBindingsAttr();
  auto signature = getBindingTypeAttr();
  if (!bindings && !signature)
    return success();
  if (!bindings || bindings.empty() || !signature || !getInterfaceAttr() ||
      !isOrderedOwner((*this)->getParentOp()))
    return emitOpError("bindings require a nonempty ordered Method call signature");
  auto type = cast<FunctionType>(signature.getValue());
  llvm::SmallDenseSet<unsigned> bound;
  llvm::SmallDenseSet<unsigned> indexOperands;
  if (bindings.size() > type.getNumInputs())
    return emitOpError("bindings exceed the number of Method formals");
  unsigned ordinary = type.getNumInputs() - bindings.size();
  for (auto raw : bindings) {
    auto binding = dyn_cast<DictionaryAttr>(raw);
    auto index = binding ? binding.getAs<IntegerAttr>("ordinal") : IntegerAttr();
    auto fields = binding ? binding.getAs<ArrayAttr>("fields") : ArrayAttr{};
    auto row = binding ? binding.getAs<IntegerAttr>("index_operand") : IntegerAttr{};
    if (!binding || binding.size() != 2 + unsigned(bool(fields)) + unsigned(bool(row)) ||
        !binding.getAs<SymbolRefAttr>("owner") ||
        !index || index.getValue().isNegative() ||
        index.getValue().getActiveBits() > 32 ||
        index.getValue().getZExtValue() >= type.getNumInputs() ||
        !bound.insert(index.getValue().getZExtValue()).second)
      return emitOpError("bindings require distinct formal ordinals and static owners");
    if (fields && (fields.empty() || llvm::any_of(fields, [](Attribute raw) {
          auto name = dyn_cast<StringAttr>(raw);
          return !name || name.getValue().empty();
        })))
      return emitOpError("binding fields must name a nonempty Struct path");
    if (row) {
      auto operand = row.getValue();
      if (operand.isNegative() || operand.getActiveBits() > 32 ||
          operand.getZExtValue() < ordinary || operand.getZExtValue() >= getInputs().size() ||
          !indexOperands.insert(operand.getZExtValue()).second ||
          !isa<ac::BitsType>(getInputs()[operand.getZExtValue()].getType()))
        return emitOpError("binding indices must be distinct typed index operands");
    }
  }
  SmallVector<Type> supplied;
  for (auto [index, input] : llvm::enumerate(type.getInputs()))
    if (!bound.contains(index))
      supplied.push_back(input);
  if (getInputs().size() != ordinary + indexOperands.size() ||
      !llvm::equal(getInputs().take_front(ordinary).getTypes(), supplied) ||
      !llvm::equal(getOutputs().getTypes(), type.getResults()))
    return emitOpError("binding signature disagrees with supplied operands or results");
  return success();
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
  auto type = cast<FunctionType>(
      owner->getAttrOfType<TypeAttr>("function_type").getValue());
  if (!llvm::equal(getValues().getTypes(), type.getResults()))
    return emitOpError("values must match the function results");
  return success();
}

ParseResult CallOp::parse(OpAsmParser &parser, OperationState &result) {
  if (succeeded(parser.parseOptionalKeyword("ref"))) {
    FlatSymbolRefAttr formal;
    if (parser.parseLParen() ||
        parser.parseAttribute(formal, "ref_receiver", result.attributes) ||
        parser.parseRParen())
      return failure();
  } else if (failed(parser.parseOptionalKeyword("self"))) {
    SymbolRefAttr receiver;
    if (parser.parseAttribute(receiver, "receiver", result.attributes))
      return failure();
  }
  if (succeeded(parser.parseOptionalLSquare())) {
    StringAttr interface;
    if (parser.parseAttribute(interface, "interface", result.attributes) ||
        parser.parseRSquare())
      return failure();
  }
  SmallVector<OpAsmParser::UnresolvedOperand> inputs;
  FunctionType type;
  if (parser.parseOperandList(inputs, OpAsmParser::Delimiter::Paren))
    return failure();
  SmallVector<Attribute> bindings;
  llvm::SmallDenseSet<unsigned> bound;
  SmallVector<OpAsmParser::UnresolvedOperand> indices;
  SmallVector<Type> indexTypes;
  if (succeeded(parser.parseOptionalKeyword("bindings"))) {
    auto &builder = parser.getBuilder();
    if (parser.parseCommaSeparatedList(OpAsmParser::Delimiter::Paren, [&]() -> ParseResult {
          unsigned ordinal;
          SymbolRefAttr owner;
          if (parser.parseInteger(ordinal) || parser.parseEqual() || parser.parseAttribute(owner))
            return failure();
          if (!bound.insert(ordinal).second)
            return parser.emitError(parser.getCurrentLocation(), "duplicate writable formal");
          SmallVector<NamedAttribute> row{
              builder.getNamedAttr("ordinal", builder.getI64IntegerAttr(ordinal)),
              builder.getNamedAttr("owner", owner)};
          SmallVector<Attribute> fields;
          while (succeeded(parser.parseOptionalLSquare())) {
            std::string field;
            if (succeeded(parser.parseOptionalString(&field))) {
              if (parser.parseRSquare())
                return failure();
              fields.push_back(builder.getStringAttr(field));
              continue;
            }
            OpAsmParser::UnresolvedOperand index;
            Type type;
            if (parser.parseOperand(index) || parser.parseColonType(type) ||
                parser.parseRSquare())
              return failure();
            row.push_back(builder.getNamedAttr("index_operand",
                builder.getI64IntegerAttr(inputs.size() + indices.size())));
            indices.push_back(index);
            indexTypes.push_back(type);
            break;
          }
          if (!fields.empty())
            row.push_back(builder.getNamedAttr("fields", builder.getArrayAttr(fields)));
          bindings.push_back(builder.getDictionaryAttr(row));
          return success();
        }))
      return failure();
    if (bindings.empty())
      return parser.emitError(parser.getCurrentLocation(), "expected a writable binding");
  }
  if (parser.parseOptionalAttrDict(result.attributes) || parser.parseColonType(type))
    return failure();
  SmallVector<Type> supplied;
  for (auto [index, input] : llvm::enumerate(type.getInputs()))
    if (!bound.contains(index))
      supplied.push_back(input);
  if (parser.resolveOperands(inputs, supplied, parser.getCurrentLocation(), result.operands))
    return failure();
  if (parser.resolveOperands(indices, indexTypes, parser.getCurrentLocation(), result.operands))
    return failure();
  if (!bindings.empty()) {
    result.addAttribute("bindings", parser.getBuilder().getArrayAttr(bindings));
    result.addAttribute("binding_type", TypeAttr::get(type));
  }
  result.addTypes(type.getResults());
  return success();
}

void CallOp::print(OpAsmPrinter &printer) {
  printer << ' ';
  if (auto reference = getRefReceiverAttr()) {
    printer << "ref(";
    printer.printAttributeWithoutType(reference);
    printer << ')';
  } else if (auto receiver = getReceiverAttr())
    printer.printAttributeWithoutType(receiver);
  else
    printer << "self";
  if (auto interface = getInterfaceAttr()) {
    printer << '[';
    printer.printAttributeWithoutType(interface);
    printer << ']';
  }
  auto bindings = getBindingsAttr();
  auto signature = getBindingTypeAttr();
  unsigned ordinary = bindings ? cast<FunctionType>(signature.getValue()).getNumInputs() -
                                    bindings.size()
                               : getInputs().size();
  printer << '(' << getInputs().take_front(ordinary) << ')';
  if (bindings) {
    printer << " bindings(";
    llvm::interleaveComma(bindings, printer, [&](Attribute raw) {
      auto binding = cast<DictionaryAttr>(raw);
      printer << binding.getAs<IntegerAttr>("ordinal").getInt() << " = ";
      printer.printAttributeWithoutType(binding.getAs<SymbolRefAttr>("owner"));
      if (auto fields = binding.getAs<ArrayAttr>("fields"))
        for (auto field : fields) {
          printer << '[';
          printer.printAttributeWithoutType(field);
          printer << ']';
        }
      if (auto row = binding.getAs<IntegerAttr>("index_operand")) {
        auto index = getInputs()[row.getValue().getZExtValue()];
        printer << '[' << index << " : " << index.getType() << ']';
      }
    });
    printer << ')';
  }
  printer.printOptionalAttrDict((*this)->getAttrs(),
                                {"ref_receiver", "receiver", "interface", "bindings",
                                 "binding_type"});
  printer << " : ";
  if (signature)
    printer << signature.getValue();
  else
    printer.printFunctionalType(getInputs().getTypes(), getOutputs().getTypes());
}

void CallOp::getEffects(
    llvm::SmallVectorImpl<MemoryEffects::EffectInstance> &effects) {
  // A local interface may access state or resources. Closed-package analysis
  // resolves the actual receiver and effects before scheduling or lowering.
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

LogicalResult PrimitiveOp::verify() {
  if (!isa<mlir::ModuleOp>((*this)->getParentOp()))
    return emitOpError("requires package placement");
  if (getNativeKind().empty() || getVersionAttr().getInt() <= 0)
    return emitOpError("native kind and positive version are required");
  return success();
}

LogicalResult VarOp::verify() {
  if (!isa<ModuleOp>((*this)->getParentOp()))
    return emitOpError("requires direct gfir.module placement");
  if (Value reset = getResetValue();
      reset && !ac::areEquivalentHardwareTypes(getInitial().getType(),
                                                reset.getType()))
    return emitOpError("reset value requires the same type as the initializer");
  return success();
}

void VarOp::getEffects(
    llvm::SmallVectorImpl<MemoryEffects::EffectInstance> &effects) {
  effects.emplace_back(MemoryEffects::Allocate::get(),
                       ac::SourceStateResource::get());
}

LogicalResult ReadOp::verify() {
  if (!isValueOwner((*this)->getParentOp()))
    return emitOpError("requires a module graph or ordered body");
  return success();
}

void ReadOp::getEffects(
    llvm::SmallVectorImpl<MemoryEffects::EffectInstance> &effects) {
  effects.emplace_back(MemoryEffects::Read::get(),
                       ac::SourceStateResource::get());
}

LogicalResult StructUpdateOp::verify() {
  auto *owner = (*this)->getParentOp();
  while (isa_and_nonnull<IfOp, LoopOp>(owner))
    owner = owner->getParentOp();
  auto package = (*this)->getParentOfType<mlir::ModuleOp>();
  if (!package || !package->hasAttr("gfir.hierarchy") ||
      !isa_and_nonnull<RuleOp, MethodOp>(owner))
    return emitOpError("requires an ordered hierarchy Rule or Method body");
  if (getResult().getType() != getRecord().getType())
    return emitOpError("result must retain its record type");
  if (getFields().empty() || llvm::any_of(getFields(), [](Attribute field) {
        return cast<StringAttr>(field).getValue().empty();
      }))
    return emitOpError("field path must contain nonempty names");
  // The closed package resolves every nominal field and its payload type.
  return success();
}

ParseResult WriteOp::parse(OpAsmParser &parser, OperationState &result) {
  FlatSymbolRefAttr state;
  OpAsmParser::UnresolvedOperand value, index;
  Type valueType, indexType;
  if (parser.parseAttribute(state, "state", result.attributes))
    return failure();
  SmallVector<Attribute> fields;
  bool indexed = false;
  while (succeeded(parser.parseOptionalLSquare())) {
    std::string field;
    if (succeeded(parser.parseOptionalString(&field))) {
      if (field.empty())
        return parser.emitError(parser.getCurrentLocation(), "field name must be nonempty");
      if (parser.parseRSquare())
        return failure();
      fields.push_back(parser.getBuilder().getStringAttr(field));
      continue;
    }
    if (parser.parseOperand(index) || parser.parseColonType(indexType) ||
        parser.parseRSquare())
      return failure();
    indexed = true;
    break;
  }
  if (!fields.empty())
    result.addAttribute("fields", parser.getBuilder().getArrayAttr(fields));
  if (parser.parseComma() || parser.parseOperand(value) ||
      parser.parseOptionalAttrDict(result.attributes) ||
      parser.parseColonType(valueType) ||
      parser.resolveOperand(value, valueType, result.operands))
    return failure();
  if (indexed && parser.resolveOperand(index, indexType, result.operands))
    return failure();
  return success();
}

void WriteOp::print(OpAsmPrinter &printer) {
  printer << ' ';
  printer.printAttributeWithoutType(getStateAttr());
  if (auto fields = getFieldsAttr())
    for (Attribute field : fields) {
      printer << '[';
      printer.printAttributeWithoutType(field);
      printer << ']';
    }
  if (auto index = getIndex())
    printer << '[' << index << " : " << index.getType() << ']';
  printer << ", " << getValue();
  printer.printOptionalAttrDict((*this)->getAttrs(), {"state", "fields"});
  printer << " : " << getValue().getType();
}

LogicalResult WriteOp::verify() {
  if (!isOrderedOwner((*this)->getParentOp()))
    return emitOpError("requires an ordered Rule or Method body");
  if (getIndex() && !isa<ac::BitsType>(getIndex().getType()))
    return emitOpError("dynamic table index must have a Bits type");
  if (auto fields = getRowFieldsAttr())
    if (!getIndex() || fields.empty() || llvm::any_of(fields, [](Attribute field) {
          return cast<StringAttr>(field).getValue().empty();
        }))
      return emitOpError("row fields require one index and nonempty names");
  if (auto fields = getFieldsAttr())
    if (fields.empty() || llvm::any_of(fields, [](Attribute field) {
          return cast<StringAttr>(field).getValue().empty();
        }))
      return emitOpError("field path must contain nonempty names");
  return success();
}

void WriteOp::getEffects(
    llvm::SmallVectorImpl<MemoryEffects::EffectInstance> &effects) {
  effects.emplace_back(MemoryEffects::Write::get(),
                       ac::SourceStateResource::get());
}

ParseResult RuleOp::parse(OpAsmParser &parser, OperationState &result) {
  return parseOrderedCallable(parser, result, /*isRule=*/true);
}

void RuleOp::print(OpAsmPrinter &printer) {
  printOrderedCallable(printer, *this, getSymName(), getFunctionType(), getBody());
}

LogicalResult RuleOp::verify() {
  if (!llvm::equal(getCaptures().getTypes(), getFunctionType().getInputs()))
    return emitOpError("capture types must match the Rule inputs");
  return verifyOrderedCallable(*this, getFunctionType(), getBody());
}

LogicalResult RuleOp::verifyRegions() {
  return verifyOrderedTerminator(*this, getBody());
}

LogicalResult ResultOp::verify() {
  Operation *owner = (*this)->getParentOp();
  if (!isa<ModuleOp>(owner))
    return emitOpError("requires direct gfir.module placement");
  auto rule = dyn_cast_or_null<RuleOp>(
      SymbolTable::lookupSymbolIn(owner, getRuleAttr()));
  if (!rule)
    return emitOpError("requires a local autonomous Rule");
  int64_t ordinal = getOrdinalAttr().getInt();
  if (ordinal < 0 || uint64_t(ordinal) >= rule.getFunctionType().getNumResults())
    return emitOpError("result ordinal is outside the Rule signature");
  if (getValue().getType() != rule.getFunctionType().getResult(ordinal))
    return emitOpError("result type must match the Rule signature");
  return success();
}

ParseResult MethodOp::parse(OpAsmParser &parser, OperationState &result) {
  return parseOrderedCallable(parser, result, /*isRule=*/false);
}

void MethodOp::print(OpAsmPrinter &printer) {
  printOrderedCallable(printer, *this, getSymName(), getFunctionType(), getBody());
}

LogicalResult MethodOp::verify() {
  if (failed(verifyOrderedCallable(*this, getFunctionType(), getBody())))
    return failure();
  llvm::SmallDenseSet<unsigned> ordinals;
  if (auto writable = getWritableAttr())
    for (auto row : writable) {
      auto ordinal = dyn_cast<IntegerAttr>(row.getValue());
      if (row.getName().getValue().empty() || !ordinal ||
          ordinal.getValue().isNegative() || ordinal.getValue().getActiveBits() > 32 ||
          ordinal.getValue().getZExtValue() >= getFunctionType().getNumInputs() ||
          !ordinals.insert(ordinal.getValue().getZExtValue()).second ||
          SymbolTable::lookupSymbolIn((*this)->getParentOp(), row.getName()))
        return emitOpError("writable names must identify distinct otherwise unbound formals");
    }
  return success();
}

LogicalResult MethodOp::verifyRegions() {
  return verifyOrderedTerminator(*this, getBody());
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
  if (!isOrderedOwner((*this)->getParentOp()))
    return emitOpError("requires an ordered body");
  if (!isa<ac::BitsType>(getPredicate().getType()))
    return emitOpError("condition requires a Bits type");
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
      parser.resolveOperands(initial, signature.getInputs(), parser.getCurrentLocation(),
                             result.operands))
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
  if (!isValueOwner((*this)->getParentOp()))
    return emitOpError("requires a value or ordered body");
  if (getTripCountAttr().getInt() < 0)
    return emitOpError("range requires a nonnegative i64 trip count");
  if (getNumResults() != getInitial().size() + 1 ||
      !llvm::equal(getInitial().getTypes(), getResults().drop_back().getTypes()) ||
      !isa<ac::BitsType>(getResults().back().getType()))
    return emitOpError("results must preserve carried types followed by natural Bits1");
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
  return acir::detail::parseLoopStep(parser, result);
}

void StepOp::print(OpAsmPrinter &printer) {
  acir::detail::printLoopStep(printer, getOperation(), getValues(), getBreakIf());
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
  Operation *owner = (*this)->getParentOp();
  while (isa_and_nonnull<IfOp, LoopOp>(owner))
    owner = owner->getParentOp();
  if (!isa_and_nonnull<RuleOp, MethodOp>(owner))
    return emitOpError("effect requires an ordered Rule or Method body");
  if (auto reference = getSourceSiteAttr()) {
    auto package = (*this)->getParentOfType<mlir::ModuleOp>();
    StringRef operation = getKind() == "assert" ? "ac.expect" : "ac.observe";
    if (!package || !ac::detail::lookupAuthoredSiteLocation(
            package->getAttrOfType<ArrayAttr>(ac::detail::sourceSitesAttr),
            reference, operation))
      return emitOpError("source_site must resolve to an authored effect location");
  }
  if (auto logicalOwner = getLogicalOwnerAttr()) {
    if (getKind() == "assert")
      return emitOpError("only an observation can carry a flattened owner path");
    if (failed(ac::detail::verifyFlattenedObservationPath(
            logicalOwner, [&] { return emitOpError(); })))
      return failure();
  }
  if (getKind() == "assert") {
    if (getValues().size() != 1 || !isa<ac::BitsType>(getValues().front().getType()) ||
        getSpecAttr())
      return emitOpError("assertion requires one Bits predicate");
  } else if ((getKind() != "log" && getKind() != "report") || !getSpecAttr() ||
             getMessageAttr()) {
    return emitOpError("effect requires assert or a log/report spec");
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

LogicalResult GuardOp::verify() {
  if (!isOrderedOwner((*this)->getParentOp()))
    return emitOpError("requires an ordered body");
  if (!isa<ac::BitsType>(getPredicate().getType()))
    return emitOpError("guard requires a Bits predicate");
  return success();
}

void GuardOp::getEffects(
    llvm::SmallVectorImpl<MemoryEffects::EffectInstance> &effects) {
  effects.emplace_back(MemoryEffects::Write::get(), ac::SourceCheckResource::get());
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
        return parser.emitError(parser.getCurrentLocation(), "duplicate root attribute ") << local;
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
  return success();
}

} // namespace acir::gfir
