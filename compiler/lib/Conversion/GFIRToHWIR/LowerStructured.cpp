// GFIR retains module instances and typed call bindings. This
// refinement turns those bindings into the common hardware graph directly.
#include "pycircuit/Conversion/GFIRToHWIR.h"
#include "LowerConstruction.h"
#include "LowerStructuredClocked.h"
#include "LowerStructuredInputs.h"
#include "Dialect/ACIR/HardwareSourceCheckPreflight.h"
#include "Dialect/ACIR/SourceCheckBudget.h"

#include "pycircuit/Dialect/ACIR/ACIRDialect.h"
#include "pycircuit/Dialect/ACIR/ACIROps.h"
#include "pycircuit/Dialect/ACIR/HWIRPackageValidation.h"
#include "pycircuit/Dialect/GFIR/GFIRDialect.h"
#include "pycircuit/Dialect/GFIR/StructuredProgram.h"

#include "mlir/IR/Builders.h"
#include "mlir/IR/IRMapping.h"
#include "mlir/IR/SymbolTable.h"
#include "mlir/IR/Verifier.h"
#include "mlir/Pass/Pass.h"
#include "llvm/ADT/BitVector.h"
#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/ADT/StringMap.h"
#include "llvm/ADT/APSInt.h"
#include <functional>
#include <utility>

using namespace mlir;

namespace acir {
namespace {

Value pureLoopConstant(OpBuilder &builder, Location loc, Type type, uint64_t value) {
  OperationState literal(loc, ac::BitsConstantOp::getOperationName());
  literal.addTypes(type);
  literal.addAttribute("value", ac::MathIntAttr::get(
      builder.getContext(), llvm::APSInt::getUnsigned(value)));
  return builder.create(literal)->getResult(0);
}

uint64_t pureLoopOccurrences(gfir::LoopOp loop) {
  using Budget = ac::detail::SourceCheckBudget;
  uint64_t occurrences = 1;
  for (auto child : loop.getBody().front().getOps<gfir::LoopOp>())
    occurrences = Budget::add(occurrences, pureLoopOccurrences(child));
  return Budget::multiply(occurrences, loop.getTripCountAttr().getInt());
}

void materializePureLoop(gfir::LoopOp loop, OpBuilder &builder, IRMapping &mapping) {
  auto &body = loop.getBody().front();
  auto step = cast<gfir::StepOp>(body.getTerminator());
  SmallVector<Value> carries;
  for (Value initial : loop.getInitial())
    carries.push_back(mapping.lookupOrDefault(initial));
  uint64_t count = loop.getTripCountAttr().getInt();
  for (uint64_t iteration = 0; iteration < count; ++iteration) {
    IRMapping local(mapping);
    local.map(body.getArguments().drop_front(), carries);
    for (Operation &operation : body.without_terminator()) {
      if (auto index = dyn_cast<gfir::OrdinalBitsOp>(operation)) {
        local.map(index.getValue(), pureLoopConstant(builder, index.getLoc(),
                                                    index.getValue().getType(), iteration));
      } else if (auto nested = dyn_cast<gfir::LoopOp>(operation)) {
        materializePureLoop(nested, builder, local);
      } else {
        builder.clone(operation, local);
      }
    }
    carries.clear();
    for (Value value : step.getValues())
      carries.push_back(local.lookupOrDefault(value));
  }
  mapping.map(loop.getResults().drop_back(), carries);
  auto natural = loop.getResults().back();
  if (!natural.use_empty())
    mapping.map(natural, pureLoopConstant(builder, loop.getLoc(), natural.getType(), 1));
}

bool supportsAutonomousFifo(const gfir::StructuredProgram &program) {
  const auto &root = program.definitions[program.rootIndex];
  auto entry = program.root;
  if (entry.getKind() != "module" || !root.clocked ||
      !root.clockedCalls.empty() || root.hasChecks())
    return false;
  const auto &plan = *root.clocked;
  if (!plan.variables.empty() || !plan.methods.empty() || !plan.rules.empty() ||
      !plan.memories.empty() || plan.fifos.size() != 1)
    return false;
  if (llvm::any_of(program.definitions, [](const gfir::StructuredDefinition &def) {
        auto module = def.module;
        return llvm::any_of(module.getBody().front(), [](Operation &op) {
          return isa<gfir::RegisterOp, gfir::ExplicitMemoryOp>(op);
        });
      }))
    return false;
  // One raw FIFO owns the only state update. Its native edge checks can
  // reject before commit without coordinating another storage endpoint.
  const auto &fifo = plan.fifos.front();
  return fifo.rawInput && fifo.rawOutput && fifo.producers.empty() &&
         fifo.consumers.empty() &&
         !fifo.localPopCredit;
}

OwningOpRef<mlir::ModuleOp>
pruneUnusedAggregates(mlir::ModuleOp package,
                      const gfir::StructuredProgram &program) {
  llvm::StringMap<SmallVector<gfir::CallOp>> calls;
  for (const auto &definition : program.definitions) {
    auto module = definition.module;
    for (auto call : module.getBody().front().getOps<gfir::CallOp>()) {
      auto receiver = call.getReceiverAttr();
      if (!receiver || call.getInterfaceAttr())
        continue;
      auto instance = cast<gfir::InstanceOp>(
          SymbolTable::lookupSymbolIn(module, receiver.getRootReference()));
      calls[instance.getCallee()].push_back(call);
    }
  }

  // Keep the logical package and its prepared snapshots for behavioral
  // emission. Only the physical lowering needs to trim these private ports.
  OwningOpRef<mlir::ModuleOp> reduced;
  IRMapping mapping;
  OpBuilder builder(package.getContext());
  const auto root = program.definitions[program.rootIndex].module;
  for (const auto &definition : llvm::reverse(program.definitions)) {
    auto module = definition.module;
    auto found = calls.find(module.getSymName());
    if (module == root || found == calls.end())
      continue;
    auto current = [&](gfir::CallOp call) {
      return cast<gfir::CallOp>(reduced ? mapping.lookup(call.getOperation())
                                      : call.getOperation());
    };
    auto signature = module.getFunctionType();
    llvm::BitVector kept(signature.getNumResults(), true);
    for (auto [ordinal, type] : llvm::enumerate(signature.getResults()))
      if (isa<ac::StructType, ac::TableType>(type) &&
          llvm::all_of(found->second, [&](gfir::CallOp call) {
            return current(call).getResult(ordinal).use_empty();
          }))
        kept.reset(ordinal);
    if (kept.all())
      continue;
    if (!reduced)
      reduced = cast<mlir::ModuleOp>(package->clone(mapping));
    module = cast<gfir::ModuleOp>(mapping.lookup(module.getOperation()));
    auto yield = cast<gfir::YieldOp>(module.getBody().front().getTerminator());
    SmallVector<Value> values;
    SmallVector<Attribute> names;
    for (unsigned ordinal : kept.set_bits()) {
      values.push_back(yield.getOperand(ordinal));
      names.push_back(module.getOutputNames()[ordinal]);
    }
    module->setAttr("function_type", TypeAttr::get(
        builder.getFunctionType(signature.getInputs(), ValueRange(values).getTypes())));
    module->setAttr("output_names", builder.getArrayAttr(names));
    yield->setOperands(values);

    for (auto original : found->second) {
      auto call = current(original);
      builder.setInsertionPoint(call);
      OperationState state(call.getLoc(), call.getOperationName());
      state.addAttributes(call->getAttrs());
      state.addOperands(call.getInputs());
      for (unsigned ordinal : kept.set_bits())
        state.addTypes(call.getResult(ordinal).getType());
      auto *updated = builder.create(state);
      for (auto [index, ordinal] : llvm::enumerate(kept.set_bits()))
        call.getResult(ordinal).replaceAllUsesWith(updated->getResult(index));
      call.erase();
    }
  }
  return reduced;
}

DictionaryAttr instanceOccurrence(gfir::ModuleOp parent,
                                  gfir::InstanceOp instance, unsigned ordinal,
                                  Builder &builder) {
  if (auto source = instance->getAttrOfType<DictionaryAttr>("occurrence"))
    return source;
  auto component = builder.getDictionaryAttr({
      builder.getNamedAttr("kind", builder.getStringAttr("index")),
      builder.getNamedAttr("value", builder.getI64IntegerAttr(ordinal))});
  auto site = builder.getDictionaryAttr({
      builder.getNamedAttr("definition",
                           FlatSymbolRefAttr::get(parent.getSymNameAttr())),
      builder.getNamedAttr("ast_path", builder.getArrayAttr({component}))});
  return builder.getDictionaryAttr({
      builder.getNamedAttr("site", site),
      builder.getNamedAttr("expansion", builder.getArrayAttr({}))});
}

LogicalResult materializeDefinition(const gfir::StructuredDefinition &facts,
                                    const gfir::StructuredProgram &program,
                                    mlir::ModuleOp package) {
  auto source = facts.module;
  OpBuilder builder(package.getContext());
  builder.setInsertionPointToEnd(package.getBody());
  OperationState definition(source.getLoc(), ac::ModuleOp::getOperationName());
  for (StringRef name : {"sym_name", "source_owner"})
    definition.addAttribute(name, source->getAttr(name));
  detail::StructuredInputLayout inputLayout(facts, builder);
  auto inputTypes = std::move(inputLayout.types);
  auto inputNames = std::move(inputLayout.names);
  SmallVector<Type> outputTypes(source.getFunctionType().getResults());
  SmallVector<Attribute> outputNames(source.getOutputNames().getValue());
  unsigned sourceInputs = inputTypes.size();
  auto literal = [&](uint64_t value) {
    auto occurrence = builder.getDictionaryAttr({
        builder.getNamedAttr("site", builder.getDictionaryAttr({
            builder.getNamedAttr("definition", FlatSymbolRefAttr::get(source.getSymNameAttr())),
            builder.getNamedAttr("ast_path", builder.getArrayAttr({}))})),
        builder.getNamedAttr("expansion", builder.getArrayAttr({}))});
    auto location = builder.getDictionaryAttr({
        builder.getNamedAttr("path", source.getSourceOwner().getAs<StringAttr>("path")),
        builder.getNamedAttr("line", builder.getI64IntegerAttr(1)),
        builder.getNamedAttr("column", builder.getI64IntegerAttr(1)),
        builder.getNamedAttr("end_line", builder.getI64IntegerAttr(1)),
        builder.getNamedAttr("end_column", builder.getI64IntegerAttr(2))});
    return ac::StaticExprAttr::get(builder.getContext(), builder.getDictionaryAttr({
        builder.getNamedAttr("kind", builder.getStringAttr("literal")),
        builder.getNamedAttr("value", builder.getDictionaryAttr({
            builder.getNamedAttr("kind", builder.getStringAttr("integer")),
            builder.getNamedAttr("value", ac::MathIntAttr::get(builder.getContext(), llvm::APSInt::getUnsigned(value)))})),
        builder.getNamedAttr("origin", occurrence), builder.getNamedAttr("location", location)}));
  };
  Type bit = ac::BitsType::get(builder.getContext(), literal(1));
  if (!facts.inputAvailability.empty() || !facts.outputAvailability.empty()) {
    SmallVector<Attribute> inputValidity(inputTypes.size(), builder.getI64IntegerAttr(-1));
    for (auto [ordinal, input] : llvm::enumerate(facts.inputAvailability)) {
      inputValidity[inputLayout.companionPayloads[ordinal]] = builder.getI64IntegerAttr(inputTypes.size());
      inputTypes.push_back(bit);
      inputNames.push_back(input.name);
    }
    SmallVector<Attribute> outputValidity(outputTypes.size(), builder.getI64IntegerAttr(-1));
    for (const auto &output : facts.outputAvailability) {
      outputValidity[output.port] = builder.getI64IntegerAttr(outputTypes.size());
      outputTypes.push_back(bit);
      outputNames.push_back(output.name);
    }
    if (!facts.inputAvailability.empty())
      definition.addAttribute("ac.input_validity", builder.getArrayAttr(inputValidity));
    if (!facts.outputAvailability.empty())
      definition.addAttribute("ac.output_validity", builder.getArrayAttr(outputValidity));
    SmallVector<Attribute> defaults(facts.inputAvailability.size(), builder.getI64IntegerAttr(1));
    definition.addAttribute("ac.internal_ports", builder.getDictionaryAttr({
        builder.getNamedAttr("source_inputs", builder.getI64IntegerAttr(sourceInputs)),
        builder.getNamedAttr("source_outputs", builder.getI64IntegerAttr(source.getFunctionType().getNumResults())),
        builder.getNamedAttr("root_inputs", builder.getArrayAttr(defaults))}));
  }
  definition.addAttribute("function_type", TypeAttr::get(builder.getFunctionType(inputTypes, outputTypes)));
  definition.addAttribute("input_names", builder.getArrayAttr(inputNames));
  definition.addAttribute("output_names", builder.getArrayAttr(outputNames));
  definition.addAttribute("parameters", builder.getArrayAttr({}));
  definition.addAttribute("type_parameters", builder.getArrayAttr({}));
  definition.addRegion();
  auto module = cast<ac::ModuleOp>(builder.create(definition));
  auto *block = new Block;
  module.getBody().push_back(block);
  IRMapping mapping;
  for (unsigned index = 0; index < sourceInputs; ++index)
    block->addArgument(inputTypes[index], source.getLoc());
  builder.setInsertionPointToEnd(block);
  ac::HardwareAnalysis inputAnalysis(package);
  if (failed(inputLayout.mapInputs(*block, builder, inputAnalysis, mapping)))
    return failure();
  if (facts.explicitDomains) {
    auto domains = program.root->getAttrOfType<ArrayAttr>("domains");
    SmallVector<Attribute> names;
    SmallVector<NamedAttribute> clocks;
    for (Attribute raw : domains) {
      auto domain = cast<DictionaryAttr>(raw);
      auto name = domain.getAs<StringAttr>("name");
      auto ordinal = domain.getAs<DictionaryAttr>("clock")
                         .getAs<IntegerAttr>("input").getInt();
      auto input = source.getBody().front().getArgument(ordinal);
      auto clock = dyn_cast_if_present<BlockArgument>(mapping.lookupOrNull(input));
      if (!clock)
        return source.emitOpError("CDC clocks must lower to scalar inputs");
      names.push_back(name);
      clocks.push_back(builder.getNamedAttr(
          name, builder.getI32IntegerAttr(clock.getArgNumber())));
    }
    for (auto clock : source.getBody().front().getOps<gfir::ClockSourceOp>())
      names.push_back(clock.getDomainAttr());
    module->setAttr("ac.domain_params", builder.getArrayAttr(names));
    module->setAttr("ac.default_domain", names.front());
    module->setAttr("ac.domain_clock_inputs", builder.getDictionaryAttr(clocks));
    if (Attribute ports = source->getAttr("ac.port_domains"))
      module->setAttr("ac.port_domains", ports);
  } else if (program.namedClockDomains) {
    module->setAttr("ac.domain_params", builder.getArrayAttr({}));
  }
  llvm::DenseMap<unsigned, Value> inputCompanions;
  llvm::DenseMap<unsigned, Value> fieldInputCompanions;
  for (auto [ordinal, input] : llvm::enumerate(facts.inputAvailability)) {
    Value argument = block->addArgument(bit, source.getLoc());
    if (input.path.empty()) inputCompanions.try_emplace(input.port, argument);
    else fieldInputCompanions.try_emplace(ordinal, argument);
  }
  llvm::DenseMap<std::pair<Operation *, unsigned>, Value> childCompanions;
  llvm::DenseMap<Operation *, const gfir::StructuredDefinition *> callees;

  struct Instance {
    gfir::InstanceOp declaration;
    unsigned ordinal;
  };
  llvm::StringMap<Instance> instances;
  for (auto [ordinal, operation] : llvm::enumerate(source.getBody().front()))
    if (auto instance = dyn_cast<gfir::InstanceOp>(operation))
      instances.try_emplace(instance.getSymName(),
                            Instance{instance, static_cast<unsigned>(ordinal)});
  llvm::DenseMap<Operation *, std::pair<unsigned, unsigned>> domainInputs;
  for (const auto &call : facts.clockedCalls)
    if (call.domainInputs)
      domainInputs.try_emplace(call.operation, *call.domainInputs);

  // Make every result before binding any operand. A legal field-level graph
  // can have forward references and even a cycle at whole-operation granularity;
  // scheduling operations topologically here would incorrectly reject it.
  SmallVector<std::pair<Operation *, Operation *>> operations;
  builder.setInsertionPointToEnd(block);
  for (Operation &operation : source.getBody().front()) {
    if (isa<gfir::InstanceOp>(operation))
      continue;
    StringRef name = operation.getName().getStringRef();
    if (isa<gfir::CallOp>(operation))
      name = ac::InstanceOp::getOperationName();
    else if (isa<gfir::RegisterOp, gfir::ExplicitMemoryOp>(operation))
      name = ac::InstanceOp::getOperationName();
    else if (isa<gfir::ClockSourceOp>(operation))
      name = ac::ClockSourceOp::getOperationName();
    else if (isa<gfir::YieldOp>(operation))
      name = ac::YieldOp::getOperationName();
    OperationState state(operation.getLoc(), name);
    const gfir::StructuredDefinition *child = nullptr;
    if (auto call = dyn_cast<gfir::CallOp>(operation)) {
      auto found = instances.find(call.getReceiverAttr().getRootReference().getValue());
      // The shared analysis proves this binding; keep construction total if
      // its admitted profile changes independently of this refinement.
      if (found == instances.end())
        return call.emitOpError() << "missing verified instance declaration";
      auto instance = found->second.declaration;
      auto callee = llvm::find_if(program.definitions, [&](const auto &entry) {
        auto module = entry.module;
        return module.getSymName() == instance.getCalleeAttr().getValue();
      });
      auto target = dyn_cast_or_null<ac::ModuleOp>(
          SymbolTable::lookupSymbolIn(package, instance.getCalleeAttr()));
      if (callee == program.definitions.end() || !target)
        return call.emitOpError("missing verified callee definition");
      child = &*callee;
      callees.try_emplace(&operation, child);
      state.addTypes(target.getFunctionType().getResults());
      state.addAttribute("instance_name", instance.getSymNameAttr());
      state.addAttribute("callee", instance.getCalleeAttr());
      state.addAttribute("parameters", builder.getArrayAttr({}));
      state.addAttribute("type_arguments", builder.getArrayAttr({}));
      state.addAttribute("occurrence",
                         instanceOccurrence(source, instance,
                                            found->second.ordinal, builder));
      if (program.namedClockDomains && child->clocked)
        state.addAttribute("ac.domain_bindings", instance->getAttr("domains"));
    } else {
      state.addTypes(operation.getResultTypes());
      if (!isa<gfir::YieldOp>(operation))
        state.addAttributes(operation.getAttrs());
      if (isa<gfir::RegisterOp>(operation))
        state.addAttribute("parameters", builder.getArrayAttr({}));
      else if (isa<gfir::ClockSourceOp>(operation))
        state.addAttribute("contract", builder.getI64IntegerAttr(1));
    }
    for (unsigned index = 0; index < operation.getNumRegions(); ++index)
      state.addRegion();
    Operation *lowered = builder.create(state);
    if (child) {
      unsigned result = operation.getNumResults();
      for (const auto &output : child->outputAvailability)
        childCompanions.try_emplace(std::make_pair(&operation, output.port), lowered->getResult(result++));
    }
    operations.emplace_back(&operation, lowered);
    for (auto [original, result] :
         llvm::zip(operation.getResults(), lowered->getResults()))
      mapping.map(original, result);
  }
  Operation *yield = block->getTerminator();
  builder.setInsertionPoint(yield);
  auto make = [&](StringRef name, ValueRange operands, TypeRange types,
                  ArrayRef<NamedAttribute> attributes = {}) {
    OperationState state(source.getLoc(), name);
    state.addOperands(operands);
    state.addTypes(types);
    state.addAttributes(attributes);
    return builder.create(state);
  };
  Value one;
  auto truth = [&]() -> Value {
    if (!one)
      one = make(ac::BitsConstant4Op::getOperationName(), {}, {bit}, {
          builder.getNamedAttr("pattern", builder.getStringAttr("1"))})->getResult(0);
    return one;
  };
  ac::HardwareAnalysis analysis(package);
  auto project = [&](Value value, ArrayRef<StringAttr> path) -> FailureOr<Value> {
    for (auto field : path) {
      auto declaration = analysis.lookupStruct(cast<ac::StructType>(value.getType()));
      auto position = llvm::find_if(declaration.getFields(), [&](Attribute raw) {
        return cast<DictionaryAttr>(raw).getAs<StringAttr>("name") == field;
      });
      if (position == declaration.getFields().end()) return failure();
      auto type = cast<DictionaryAttr>(*position).getAs<TypeAttr>("type").getValue();
      value = make(ac::StructGetOp::getOperationName(), {value}, {type}, {
          builder.getNamedAttr("field", field)})->getResult(0);
    }
    return value;
  };
  llvm::DenseMap<unsigned, Value> selections;
  std::function<FailureOr<Value>(const gfir::StructuredAvailability &)> availability;
  availability = [&](const gfir::StructuredAvailability &sources) -> FailureOr<Value> {
    Value result;
    for (const auto &item : sources) {
      Value value;
      switch (item.kind) {
      case gfir::StructuredAvailabilitySource::Kind::FieldInput:
        value = fieldInputCompanions.lookup(item.index); break;
      case gfir::StructuredAvailabilitySource::Kind::Input:
        value = inputCompanions.lookup(item.index); break;
      case gfir::StructuredAvailabilitySource::Kind::PureOutput: {
        const auto &wire = facts.wires[item.index];
        const auto &child = program.definitions[wire.call->definition];
        value = childCompanions.lookup({wire.endpoint.value.getDefiningOp(),
                                       child.outputs[wire.call->output].port.port});
        break;
      }
      case gfir::StructuredAvailabilitySource::Kind::Select: {
        if (auto cached = selections.find(item.index); cached != selections.end()) {
          value = cached->second;
          break;
        }
        const auto &select = facts.availabilitySelects[item.index];
        const auto &endpoint = facts.wires[select.selector].endpoint;
        auto condition = project(mapping.lookup(endpoint.value), endpoint.path);
        auto yes = availability(select.yes), no = availability(select.no);
        if (failed(condition) || failed(yes) || failed(no)) return failure();
        value = make(ac::BitsSelectOp::getOperationName(), {*condition, *yes, *no}, {bit})->getResult(0);
        selections.try_emplace(item.index, value);
        break;
      }
      default:
        return source.emitOpError("pure Module availability requires ordinary inputs and pure calls");
      }
      if (!value) return failure();
      result = result ? make(ac::BitsBinaryOp::getOperationName(), {result, value}, {bit}, {
          builder.getNamedAttr("opcode", builder.getStringAttr("and"))})->getResult(0) : value;
    }
    return result ? result : truth();
  };
  Value noWrite;
  for (auto [sourceOp, targetOp] : operations) {
    SmallVector<Value> operands;
    const auto *child = callees.lookup(sourceOp);
    for (auto [port, operand] : llvm::enumerate(sourceOp->getOperands())) {
      Value mapped = mapping.lookupOrNull(operand);
      if (!mapped)
        return sourceOp->emitOpError()
               << "operand outside the verified structured module graph";
      bool flattened = child && llvm::any_of(child->inputAvailability, [&](const auto &input) {
        return input.port == port && !input.path.empty();
      });
      if (flattened) {
        for (const auto &input : child->inputAvailability) {
          if (input.port != port) continue;
          auto value = project(mapped, input.path);
          if (failed(value)) return failure();
          operands.push_back(*value);
        }
      } else operands.push_back(mapped);
    }
    if (auto domain = domainInputs.find(sourceOp); domain != domainInputs.end()) {
      for (unsigned wire : {domain->second.first, domain->second.second}) {
        const auto &endpoint = facts.wires[wire].endpoint;
        Value value = mapping.lookupOrNull(endpoint.value);
        if (!value || !endpoint.path.empty())
          return sourceOp->emitOpError("missing verified explicit domain input");
        operands.push_back(value);
      }
    }
    if (child) {
      // The wrapper has no transaction proposals. Each writable route keeps
      // the committed value from this actual instance as its candidate.
      unsigned firstQ = targetOp->getNumResults() - child->incomingStates.size();
      for (auto [ordinal, incoming] : llvm::enumerate(child->incomingStates)) {
        if (!incoming.writable)
          continue;
        if (!noWrite)
          noWrite = make(ac::BitsConstantOp::getOperationName(), {}, {bit}, {
              builder.getNamedAttr("value", literal(0))})->getResult(0);
        operands.append({targetOp->getResult(firstQ + ordinal), noWrite});
      }
      for (const auto &input : child->inputAvailability) {
        const auto &leaves = facts.valueWires.find(sourceOp->getOperand(input.port))->second;
        auto leaf = llvm::find_if(leaves, [&](unsigned index) {
          return facts.wires[index].endpoint.path == input.path;
        });
        if (leaf == leaves.end()) return failure();
        const auto &sources = facts.wireAvailability.empty()
            ? gfir::StructuredAvailability{} : facts.wireAvailability[*leaf];
        auto available = availability(sources);
        if (failed(available)) return failure();
        operands.push_back(*available);
      }
    }
    if (isa<gfir::YieldOp>(sourceOp))
      for (const auto &output : facts.outputAvailability) {
        auto available = availability(output.sources);
        if (failed(available)) return failure();
        operands.push_back(*available);
      }
    targetOp->setOperands(operands);
    for (auto [sourceRegion, targetRegion] :
         llvm::zip(sourceOp->getRegions(), targetOp->getRegions()))
      sourceRegion.cloneInto(&targetRegion, mapping);
  }
  return success();
}

class LowerStructuredGFIRPass
    : public PassWrapper<LowerStructuredGFIRPass,
                         OperationPass<mlir::ModuleOp>> {
public:
  MLIR_DEFINE_EXPLICIT_INTERNAL_INLINE_TYPE_ID(LowerStructuredGFIRPass)
  void getDependentDialects(DialectRegistry &registry) const override {
    registry.insert<ac::ACIRDialect, gfir::GFIRDialect>();
  }
  StringRef getArgument() const final { return "gfir-to-hwir"; }
  StringRef getDescription() const final {
    return "Materialize a verified GFIR graph as final hardware";
  }
  void runOnOperation() final {
    auto input = getOperation();
    auto candidate = detail::materializeStructuredHardware(input);
    if (failed(candidate)) {
      signalPassFailure();
      return;
    }
    // Native and HWIR validation both precede the first input mutation.
    input->setAttrs((**candidate)->getAttrs());
    input.getBodyRegion().takeBody((*candidate)->getBodyRegion());
  }
};

} // namespace

namespace detail {
FailureOr<OwningOpRef<mlir::ModuleOp>>
materializeStructuredHardware(mlir::ModuleOp package,
                              ac::detail::SourceCheckBudget *linkBudget) {
  // This lowering reads per-definition hardware plans, which do not
  // describe reference calls. Lowering such a package would ignore the
  // references instead of reporting them.
  if (package->hasAttr("gfir.hierarchy"))
    return package.emitOpError(
        "hierarchy GFIR keeps module references that hardware lowering does not "
        "read; link again without --preserve-hierarchy");
  auto constructed = materializeConstruction(package, linkBudget);
  if (failed(constructed))
    return failure();
  if (*constructed)
    package = **constructed;
  auto program = gfir::analyzeStructured(package);
  if (failed(program))
    return failure();
  bool requiresExpansion = false;
  for (auto module : package.getOps<gfir::ModuleOp>()) {
    uint64_t remaining = ac::detail::maxExpansionOccurrences;
    for (auto loop : module.getBody().front().getOps<gfir::LoopOp>()) {
      requiresExpansion = true;
      uint64_t occurrences = pureLoopOccurrences(loop);
      if (occurrences > remaining)
        return loop.emitOpError("pure loop expansion exceeds the hardware occurrences budget");
      remaining -= occurrences;
    }
  }
  OwningOpRef<mlir::ModuleOp> expanded;
  if (requiresExpansion) {
    expanded = cast<mlir::ModuleOp>(package->clone());
    for (auto module : expanded->getOps<gfir::ModuleOp>())
      for (auto loop : llvm::make_early_inc_range(module.getBody().front().getOps<gfir::LoopOp>())) {
        OpBuilder builder(loop);
        IRMapping mapping;
        materializePureLoop(loop, builder, mapping);
        for (Value result : loop.getResults())
          if (!result.use_empty())
            result.replaceAllUsesWith(mapping.lookup(result));
        loop.erase();
      }
    gfir::clearTableAnnotations(*expanded);
    if (failed(verify(*expanded)))
      return failure();
    package = *expanded;
    program = gfir::analyzeStructured(package);
    if (failed(program))
      return failure();
  }
  auto reduced = pruneUnusedAggregates(package, *program);
  if (reduced) {
    gfir::clearTableAnnotations(*reduced);
    if (failed(verify(*reduced)))
      return failure();
    package = *reduced;
    program = gfir::analyzeStructured(package);
    if (failed(program))
      return failure();
  }
  OwningOpRef<mlir::ModuleOp> candidate =
      mlir::ModuleOp::create(package.getLoc());
  OpBuilder builder(package.getContext());
  candidate->getOperation()->setAttr("ac.stage", builder.getStringAttr("final"));
  if (Attribute inventory = package->getAttr("ac.source_units"))
    candidate->getOperation()->setAttr("ac.source_units", inventory);
  if (Attribute sites = package->getAttr("ac.source_sites"))
    candidate->getOperation()->setAttr("ac.source_sites", sites);
  builder.setInsertionPointToEnd(candidate->getBody());
  for (Operation &operation : *package.getBody())
    if (isa<ac::StructOp, ac::EnumOp, ac::ModuleImportOp>(operation)) {
      Operation *copy = builder.clone(operation);
      if (isa<ac::ModuleImportOp>(copy))
        copy->removeAttr("ac.declaration_role");
    }
  for (const auto &definition : program->definitions)
    if (failed(definition.clocked
                   ? materializeStructuredClocked(definition, *program, *candidate)
                   : materializeDefinition(definition, *program, *candidate)))
      return failure();
  if (auto model = program->executionModel) {
    auto *root = SymbolTable::lookupSymbolIn(*candidate, program->root.getCalleeAttr());
    candidate->getOperation()->setAttr("ac.execution_protocol", model.get("profile"));
    auto selection = package->getAttrOfType<StringAttr>("gfir.execution_selection");
    candidate->getOperation()->setAttr("ac.execution_selection",
                                       selection ? selection : builder.getStringAttr("timing"));
    if (auto state = model.get("state_output")) {
      root->setAttr("ac.execution_model", model);
      candidate->getOperation()->setAttr("ac.execution_state_output", state);
    }
    if (auto field = model.get("publication_field"))
      candidate->getOperation()->setAttr("ac.execution_publication_field", field);
  }
  if (program->root.getKind() == "system") {
    Operation *root = SymbolTable::lookupSymbolIn(*candidate, program->root.getCalleeAttr());
    root->setAttr("ac.root_kind", builder.getStringAttr("system"));
    if (auto samples = program->root.getSystemSamplesAttr())
      root->setAttr("ac.system_samples", samples);
  }
  builder.setInsertionPointToEnd(candidate->getBody());
  OperationState system(program->root.getLoc(), ac::SystemOp::getOperationName());
  system.addAttribute("entry", builder.getDictionaryAttr({
      builder.getNamedAttr("callee", program->root.getCalleeAttr()),
      builder.getNamedAttr("parameters", builder.getArrayAttr({})),
      builder.getNamedAttr("type_arguments", builder.getArrayAttr({}))}));
  system.addAttribute("domain", builder.getStringAttr("default"));
  if (auto policy = program->root.getExecutionPolicyAttr())
    system.addAttribute("ac.execution_policy", policy);
  const auto &root = program->definitions[program->rootIndex];
  if ((root.clocked || !root.clockedCalls.empty()) &&
      !supportsAutonomousFifo(*program))
    system.addAttribute("ac.managed_sampling", builder.getUnitAttr());
  builder.create(system);
  // Generic ACIR operation clones must not leak GFIR annotations into HWIR.
  gfir::clearTableAnnotations(*candidate);
  if (failed(materializeStructuredCDC(*candidate)) || failed(verify(*candidate)))
    return failure();
  if (linkBudget ? failed(ac::detail::buildSourceCheckPlan(
                       ac::HardwareAnalysis(*candidate), *linkBudget))
                 : failed(ac::verifyHardwarePackage(*candidate)))
    return failure();
  return std::move(candidate);
}
} // namespace detail

std::unique_ptr<Pass> createLowerStructuredGFIRPass() {
  return std::make_unique<LowerStructuredGFIRPass>();
}
} // namespace acir
