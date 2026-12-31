#include "Target/GFIRToCpp/Model/TypedPlan.h"
#include "Target/GFIRToCpp/Support/CppSupport.h"
#include "pycircuit/Dialect/ACIR/ACIRDialect.h"
#include "llvm/ADT/APSInt.h"
#include "llvm/ADT/DenseSet.h"
#include "llvm/ADT/STLExtras.h"
#include <limits>
#include "llvm/Support/raw_ostream.h"

using namespace mlir;
namespace acir::gfir_to_cpp {

std::string identifier(StringRef name) {
  auto legal = target::legalizeIdentifier(name, []() -> InFlightDiagnostic {
    llvm_unreachable("verified nonempty GFIR name");
  });
  return *legal;
}

bool isTypeOrResource(Operation *op) {
  return isa<ac::StructOp, ac::EnumOp, gfir::PrimitiveOp>(op);
}

gfir::VarOp stateForAccess(const gfir::StructuredDefinition &definition,
                           Operation *access) {
  if (const auto &clocked = definition.clocked) {
    auto found = clocked->stateAccesses.find(access);
    if (found != clocked->stateAccesses.end())
      return clocked->variables[found->second];
  }
  return {};
}

namespace {
std::string nominalName(StringRef name) {
  SmallVector<StringRef> components;
  name.split(components, '.');
  std::string cpp;
  for (StringRef part : components)
    cpp += "::" + identifier(part);
  return cpp;
}

bool fitsWidth(ac::MathIntAttr number) {
  if (!number)
    return false;
  llvm::APSInt width(number.getCanonicalValue());
  return !width.isNegative() && !width.isZero() &&
         width.getLimitedValue() <= std::numeric_limits<unsigned>::max();
}

struct Registry {
  TypedPlan &plan;
  const ac::HardwareAnalysis &hardware;

  FailureOr<TypeId> add(Type t, Operation *site) {
    auto found = plan.ids.find(t);
    if (found != plan.ids.end())
      return found->second;
    ValueType entry{t, {}, {}};
    if (auto bits = dyn_cast<ac::BitsType>(t)) {
      auto width = bits.getLiteralWidth();
      if (!fitsWidth(width))
        return site->emitOpError("expected a positive concrete Bits width fitting unsigned");
      entry.cpp = "gfsim::Bits<" + width.getCanonicalValue().str() + ">";
    } else if (auto enumeration = dyn_cast<ac::EnumType>(t)) {
      auto name = enumeration.getName();
      auto decl = plan.declarations.lookup<ac::EnumOp>(name.getValue());
      if (!decl || !fitsWidth(decl.getWidth()))
        return site->emitOpError("expected a declared Enum with a representable width");
      entry.cpp = nominalName(name.getValue());
    } else if (auto table = dyn_cast<ac::TableType>(t)) {
      auto shape = hardware.getShapeInfo(table, {}, site);
      if (failed(shape))
        return failure();
      if ((*shape)->dimensions.size() != 1)
        return site->emitOpError("scheduled C++ expects a rank-one Table");
      auto row = add(table.getElementType(), site);
      if (failed(row))
        return failure();
      entry.cpp = "gfsim::Table<" + plan.types[*row].cpp + ", " +
                  std::to_string((*shape)->elementCount) + ">";
    } else if (auto record = dyn_cast<ac::StructType>(t)) {
      StringRef name = record.getName().getValue();
      auto decl = plan.declarations.lookup<ac::StructOp>(name);
      if (!decl)
        return site->emitOpError("unknown Struct type ") << name;
      entry.cpp = nominalName(name);
      for (auto attr : decl.getFields()) {
        auto field = cast<DictionaryAttr>(attr);
        auto id = add(field.getAs<TypeAttr>("type").getValue(), decl);
        if (failed(id))
          return failure();
        entry.fields.emplace_back(identifier(field.getAs<StringAttr>("name").str()), *id);
      }
    } else {
      return site->emitOpError("unsupported two-state value type ") << t;
    }
    TypeId id = plan.types.size();
    plan.ids.try_emplace(t, id);
    plan.types.push_back(std::move(entry));
    return id;
  }
};

// Keep an Enum nominal even if its physical code has no named member.
// The carrier is exactly W bits, including for enums wider than uint64_t.
void emitEnum(llvm::raw_ostream &out, StringRef name, ac::EnumOp decl) {
  auto width = decl.getWidth().getCanonicalValue();
  auto memberName = [&](Attribute attr) {
    auto member = cast<DictionaryAttr>(attr).getAs<StringAttr>("name").getValue();
    auto id = identifier(member);
    return id == name ? target::encodedIdentifier(member) : id;
  };
  out << "struct " << name << " {\n"
      << "    ::gfsim::Bits<" << width << "> pyc_code{};\n";
  for (Attribute attr : decl.getMembers())
    out << "    static const " << name << " " << memberName(attr) << ";\n";
  out << "    bool operator==(const " << name << "&) const = default;\n"
      << "    static bool pyc_member(const ::gfsim::Bits<" << width
      << ">& pyc_raw) noexcept {\n        return ";
  llvm::interleave(decl.getMembers(), out, [&](Attribute member) {
    out << "pyc_raw == " << memberName(member) << ".pyc_code";
  }, " || ");
  out << ";\n    }\n};\n";
  for (Attribute attr : decl.getMembers()) {
    auto value = cast<DictionaryAttr>(attr).getAs<ac::MathIntAttr>("code");
    llvm::APSInt code(value.getCanonicalValue());
    out << "inline const " << name << " " << name << "::" << memberName(attr)
        << "{::gfsim::Bits<" << width << ">{";
    for (unsigned i = 0; i < code.getActiveWords(); ++i)
      out << (i ? ", " : "") << code.getRawData()[i] << "ULL";
    out << "}};\n";
  }
}

// Follow verified receiver steps rather than textual symbol paths. Accesses
// through an alias stay relative to the formal even when several formals
// denote the same instance in one occurrence of the enclosing module.
LogicalResult bindMethod(CppModel &model, unsigned index,
                         const gfir::StructuredClocked &clocked,
                         gfir::CallOp call) {
  auto &plan = *model.hierarchy;
  auto binding = plan.program.methodBinding(clocked, call);
  if (failed(binding))
    return failure();
  if (!binding->forwarded.empty() ||
      (binding->receiver && !binding->receiver->formals.empty()))
    return call.emitOpError("bound writable Method formals are unsupported");

  auto &bindings = plan.bindings[index];
  auto &method = bindings.methods[call];
  if (const auto *receiver = binding->receiver) {
    if (receiver->formal) {
      const auto &ref = bindings.references[*receiver->formal];
      method.callee = ref.member + "->";
      index = ref.definition;
    }
    for (gfir::InstanceOp step : receiver->path) {
      const auto &module = model.modules[index];
      auto childIndex = module.instanceByName.at(step.getSymName());
      const auto &child = module.instances[childIndex];
      method.callee += child.member + ".";
      index = child.definition;
    }
  }
  method.callee += "method_" + identifier(binding->target.getSymName());
  for (const auto &input : binding->inputs)
    method.arguments.push_back(input.second);
  return success();
}

// Resolve uses only after the declaration walk: a borrower may precede its
// actual in the parent. The same verified routes also bind GFIR occurrences.
LogicalResult bindModule(CppModel &model, unsigned index,
                         const gfir::StructuredDefinition &def,
                         ArrayRef<gfir::CallOp> calls) {
  const auto &module = model.modules[index];
  auto &plan = *model.hierarchy;
  auto &bindings = plan.bindings[index];
  auto &program = plan.program;
  auto childIndex = [&](gfir::InstanceOp child) {
    return module.instanceByName.at(child.getSymName());
  };
  for (const auto &child : module.instances) {
    auto found = program.referenceActuals.find(child.declaration);
    if (found == program.referenceActuals.end())
      continue;
    const auto &refs = plan.bindings[child.definition].references;
    for (auto [i, actual] : llvm::enumerate(found->second)) {
      auto source = actual.local
                        ? "&" + module.instances[childIndex(actual.local)].member
                        : bindings.references[*actual.formal].member;
      bindings.links.emplace_back(child.member + "." + refs[i].member,
                                  std::move(source));
    }
  }
  for (gfir::CallOp call : calls) {
    if (auto receiver = program.graphReceivers.lookup(call)) {
      bindings.graphCalls.try_emplace(call, childIndex(receiver));
      continue;
    }
    if (!def.clocked)
      return call.emitOpError("unsupported module graph interface");
    if (!def.clocked->fifoCalls.contains(call) &&
        !def.clocked->transactionMemoryCalls.contains(call) &&
        failed(bindMethod(model, index, *def.clocked, call)))
      return failure();
  }
  return success();
}

LogicalResult bindPorts(CppModel &model) {
  if (!model.ports)
    return success();
  auto &root = model.modules[model.rootModule];
  auto &plan = *model.hierarchy;
  auto &ports = *model.ports;
  auto signature = cast<FunctionType>(
      root.op->getAttrOfType<TypeAttr>("function_type").getValue());
  auto collect = [&](StringRef attribute, ArrayRef<Type> types,
                     std::vector<Port> &dest, StringRef prefix) -> LogicalResult {
    auto names = root.op->getAttrOfType<ArrayAttr>(attribute);
    if (!names || names.size() != types.size())
      return root.op->emitOpError("missing public port names");
    for (auto [i, t] : llvm::enumerate(types))
      dest.push_back({identifier(cast<StringAttr>(names[i]).getValue()), plan.type(t),
                      prefix.str() + std::to_string(i)});
    return success();
  };
  if (failed(collect("input_names", signature.getInputs(), ports.inputs, "input_")) ||
      failed(collect("output_names", signature.getResults(), ports.outputs, "output_")))
    return failure();
  return success();
}
} // namespace

LogicalResult planTypedModel(CppModel &model,
                             const ac::HardwareAnalysis &hardware) {
  auto &plan = *model.hierarchy;
  auto &program = plan.program;
  auto schedule = buildSchedulePlan(program, MergePolicy::LinearChain, model.staticLoopReuse);
  if (failed(schedule))
    return failure();
  plan.schedule = std::move(*schedule);
  plan.bindings.resize(model.modules.size());
  // The shared class needs the union of calls from all its occurrences.
  // Bound effects already include nested calls and skip zero-trip bodies.
  // An uncalled Method can capture graph values with no scheduled storage.
  const auto &analysis = *program.transactions;
  llvm::DenseSet<Operation *> liveCallables;
  for (const auto &tx : analysis.transactions) {
    liveCallables.insert(tx.rule);
    for (const auto &effect : tx.effects)
      if (effect.kind == gfir::BoundEffect::Call)
        liveCallables.insert(effect.target);
  }
  Registry registry{plan, hardware};
  if (program.clocks)
    for (const auto &channel : program.clocks->channels)
      if (failed(registry.add(channel.element, program.root)))
        return failure();
  for (auto [index, def] : llvm::enumerate(program.definitions)) {
    gfir::ModuleOp op = def.module;
    auto &module = model.modules[index];
    if (auto refs = op.getRefFormalsAttr())
      for (Attribute raw : refs) {
        auto row = cast<DictionaryAttr>(raw);
        auto name = row.getAs<StringAttr>("name").getValue();
        auto target = row.getAs<FlatSymbolRefAttr>("target").getValue();
        auto found = program.definitionIds.find(plan.declarations.lookup(target));
        if (found == program.definitionIds.end())
          return op.emitOpError("unknown Module reference target ") << target;
        plan.bindings[index].references.push_back(
            {"ref_" + identifier(name), found->second});
      }
    module.collectsQueues = def.clocked && !def.clocked->fifos.empty();
    if (def.clocked) {
      for (auto &fifo : def.clocked->fifos)
        if (failed(registry.add(fifo.element, op)))
          return failure();
      for (const auto &memory : def.clocked->memories) {
        if (!memory.isTransactionalSync() ||
            !isa<ac::BitsType, ac::StructType, ac::EnumType>(memory.element))
          return memory.instance->emitOpError(
              "behavioral C++ requires transactional sync_mem with a Bits, Struct or Enum payload");
        if (!program.memoryAnalysis)
          return memory.instance->emitOpError("missing bound Memory analysis");
        if (failed(registry.add(memory.element, memory.instance)))
          return failure();
      }
    }
    SmallVector<gfir::CallOp, 4> calls;
    auto walk = op->walk<WalkOrder::PreOrder>([&](Operation *item) -> WalkResult {
      // Construction integers do not participate in hardware type allocation.
      if (isa<gfir::StaticForOp>(item))
        return WalkResult::skip();
      if (isa<gfir::RuleOp, gfir::MethodOp>(item) && !liveCallables.contains(item))
        return WalkResult::skip();
      if (auto tableIndex = dyn_cast<ac::TableIndexOp>(item)) {
        auto shape = hardware.getShapeInfo(tableIndex.getShape(), {}, item);
        if (failed(shape))
          return WalkResult::interrupt();
        plan.indexShapes.try_emplace(tableIndex.getShape(), *shape);
      }
      for (Type type : item->getResultTypes())
        if (failed(registry.add(type, item)))
          return WalkResult::interrupt();
      if (auto loop = dyn_cast<gfir::LoopOp>(item); loop && !loop.getTripCount())
        return WalkResult::skip();
      for (auto &region : item->getRegions())
        for (auto &block : region)
          for (Type type : block.getArgumentTypes())
            if (!type.isInteger(64) && failed(registry.add(type, item)))
              return WalkResult::interrupt();
      if (auto call = dyn_cast<gfir::CallOp>(item))
        calls.push_back(call);
      if (isa<gfir::MethodOp>(item))
        module.methods.push_back(item);
      if (auto child = dyn_cast<gfir::InstanceOp>(item)) {
        auto callee = child.getCalleeAttr().getValue();
        auto found = program.definitionIds.find(plan.declarations.lookup(callee));
        if (found != program.definitionIds.end()) {
          Instance instance;
          instance.symbol = child.getSymName().str();
          instance.member = "child_" + identifier(instance.symbol);
          instance.definition = found->second;
          instance.declaration = item;
          // The verified definition order places owned children first.
          module.collectsQueues |= model.modules[instance.definition].collectsQueues;
          module.instanceByName[instance.symbol] = module.instances.size();
          module.instances.push_back(std::move(instance));
        }
      }
      if (auto rule = dyn_cast<gfir::RuleOp>(item)) {
        Rule r;
        r.op = rule;
        r.symbol = rule.getSymName().str();
        r.name = identifier(r.symbol);
        module.rules.push_back(std::move(r));
      }
      return WalkResult::advance();
    });
    if (walk.wasInterrupted())
      return failure();
    if (def.construction)
      planStaticStorage(model, index, def);
    if (failed(bindModule(model, index, def, calls)))
      return failure();
  }
  if (failed(planAggregateTransfers(model, hardware)))
    return failure();
  for (auto &[key, state] : analysis.states) {
    auto &capacity = plan.writers[key.second];
    capacity = std::max(capacity, unsigned(state.writers.size()));
  }
  if (const auto &memories = program.memoryAnalysis) {
    // Repeated calls through aliases or exclusive branches share the outer
    // Rule's fire flag and need only one candidate per physical port.
    auto countOwners = [&](ArrayRef<unsigned> accesses) {
      llvm::SmallDenseSet<unsigned, 4> owners;
      for (unsigned id : accesses)
        owners.insert(memories->accesses[id].transaction);
      return static_cast<unsigned>(owners.size());
    };
    for (const auto &memory : memories->memories) {
      auto &slots = plan.memorySlots[memory.resource.declaration];
      slots.requesters = std::max(slots.requesters, countOwners(memory.requests));
      slots.writers = std::max(slots.writers, countOwners(memory.writes));
    }
  }
  if (program.queueAnalysis) {
    auto &queues = *program.queueAnalysis;
    // A Method body may be reached in several contexts. Include a credit
    // test only if at least one bound invocation can use that source.
    for (const auto &access : queues.accesses) {
      const auto &check = access.admission;
      if (check.check != gfir::QueueAdmission::SpaceOrPop)
        continue;
      auto *op = analysis.transactions[access.transaction].effects[access.step].site;
      auto &credit = plan.pushCredit[op];
      credit.earlier |= !check.priorPops.empty();
      credit.external |= check.rawPop || !check.externalPops.empty();
    }
    std::vector<unsigned> pops(analysis.transactions.size());
    for (auto &queue : queues.queues) {
      auto &capacity = plan.writers[queue.resource.declaration];
      capacity = std::max(capacity, unsigned(queue.pushes.size()));
      for (unsigned id : queue.pops)
        plan.popCapacity = std::max(plan.popCapacity,
                                    ++pops[queues.accesses[id].transaction]);
    }
  }
  return bindPorts(model);
}

std::string typedSupport(const TypedPlan &plan) {
  std::string text;
  llvm::raw_string_ostream out(text);
  if (!plan.memorySlots.empty())
    out << "#include <gfsim/sim_memory.h>\n";
  if (plan.program.clocks)
    out << "#include <gfsim/sim_async_fifo.h>\n";
  out << R"cpp(
#include <gfsim/rule_frame.h>
#include <gfsim/state_table.h>
#include <gfsim/wire.h>
#include <exception>
#include <limits>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <tuple>
#include <utility>
namespace pyc_model {
struct Unavailable {};
template<class F> bool take(F predicate) {
    try { return predicate(); }
    catch (const Unavailable&) { return false; }
}
template<class Rows, class Source, unsigned W>
auto row(const Source &rows, const gfsim::Bits<W> &index) {
    if (!Rows::inRange(index)) throw std::out_of_range("two-state Table read");
    return rows.read(index.value());
}
// assign executes immediately at the statically scheduled point. read never
// traverses dependencies. An unused arm cannot fail its enclosing Rule.
template<class T> struct Computed {
    std::optional<T> value;
    std::exception_ptr fault;
    template<class F> void assign(F expression) {
        fault = {};
        try { value.emplace(expression()); }
        catch (const Unavailable&) { value.reset(); }
        catch (const std::out_of_range&) {
            value.reset();
            fault = std::current_exception();
        }
    }
    const T& read() const {
        if (value) return *value;
        if (fault) std::rethrow_exception(fault);
        throw Unavailable{};
    }
};
template<unsigned W> unsigned amount(const gfsim::Bits<W>& v) noexcept {
    constexpr unsigned limit = std::numeric_limits<unsigned>::max();
    for (unsigned i = 1; i < gfsim::Bits<W>::kWords; ++i)
        if (v.word(i)) return limit;
    return v.value() > limit ? limit : static_cast<unsigned>(v.value());
}
using Frame = gfsim::RuleFrame<)cpp" << plan.popCapacity << ">;\n}\n";
  for (const auto &entry : plan.types) {
    if (!isa<ac::StructType, ac::EnumType>(entry.type))
      continue;
    auto [ns, name] = StringRef(entry.cpp).rsplit("::");
    if (!ns.empty())
      out << "namespace " << ns.drop_front(2) << " {\n";
    if (auto e = dyn_cast<ac::EnumType>(entry.type)) {
      emitEnum(out, name,
               plan.declarations.lookup<ac::EnumOp>(e.getName().getValue()));
      if (!ns.empty())
        out << "}\n";
      out << "template<> struct gfsim::hardware_traits<" << entry.cpp
          << "> : gfsim::hardware_struct_traits<" << entry.cpp << ", &"
          << entry.cpp << "::pyc_code> {};\n";
      continue;
    }
    out << "struct " << name << " {\n";
    for (auto &[field, type] : entry.fields)
      out << "    " << plan.types[type].cpp << " " << field << "{};\n";
    out << "};\n";
    if (!ns.empty())
      out << "}\n";
    out << "template<> struct gfsim::hardware_traits<" << entry.cpp
        << "> : gfsim::hardware_struct_traits<" << entry.cpp;
    for (auto &[field, type] : entry.fields)
      out << ", &" << entry.cpp << "::" << field;
    out << "> {};\n";
  }
  return text;
}
} // namespace acir::gfir_to_cpp
