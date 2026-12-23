#include "Target/GFIRToCpp/Model/TypedPlan.h"
#include "Target/GFIRToCpp/Support/CppSupport.h"
#include "pycircuit/Dialect/ACIR/ACIRDialect.h"
#include "llvm/ADT/STLExtras.h"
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
  return isa<ac::StructOp, gfir::PrimitiveOp>(op);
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

struct Registry {
  TypedPlan &plan;
  llvm::StringMap<ac::StructOp> records;

  FailureOr<TypeId> add(Type t, Operation *site) {
    auto found = plan.ids.find(t);
    if (found != plan.ids.end())
      return found->second;
    ValueType entry{t, {}, {}};
    if (auto bits = dyn_cast<ac::BitsType>(t)) {
      auto width = literalInteger(bits.getLiteralWidth());
      if (!width || !*width || *width > 64)
        return site->emitOpError("expected a concrete Bits width in 1..64");
      entry.cpp = "gfsim::Bits<" + std::to_string(*width) + ">";
    } else if (auto record = dyn_cast<ac::StructType>(t)) {
      StringRef name = record.getName().getValue();
      auto decl = records.lookup(name);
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

LogicalResult planTypedModel(ModuleOp package, CppModel &model) {
  auto &plan = *model.hierarchy;
  auto &program = plan.program;
  auto schedule = buildSchedulePlan(program);
  if (failed(schedule))
    return failure();
  plan.schedule = std::move(*schedule);
  plan.bindings.resize(model.modules.size());
  Registry registry{plan, {}};
  for (auto decl : package.getOps<ac::StructOp>())
    registry.records.try_emplace(decl.getSymName(), decl);
  for (auto [id, def] : llvm::enumerate(program.definitions)) {
    gfir::ModuleOp op = def.module;
    unsigned index = model.bySymbol.lookup(op.getSymName());
    auto &module = model.modules[index];
    plan.definition.try_emplace(op, id);
    model.outputOrder.push_back(index);
    if (auto refs = op.getRefFormalsAttr())
      for (Attribute raw : refs) {
        auto row = cast<DictionaryAttr>(raw);
        auto name = row.getAs<StringAttr>("name").getValue();
        auto target = row.getAs<FlatSymbolRefAttr>("target").getValue();
        auto found = model.bySymbol.find(target);
        if (found == model.bySymbol.end())
          return op.emitOpError("unknown Module reference target ") << target;
        plan.bindings[index].references.push_back(
            {"ref_" + identifier(name), found->second});
      }
    module.collectsQueues = def.clocked && !def.clocked->fifos.empty();
    if (def.clocked)
      for (auto &fifo : def.clocked->fifos)
        if (failed(registry.add(fifo.element, op)))
          return failure();
    SmallVector<gfir::CallOp, 4> calls;
    auto walk = op->walk([&](Operation *item) -> WalkResult {
      for (Type type : item->getResultTypes())
        if (failed(registry.add(type, item)))
          return WalkResult::interrupt();
      for (auto &region : item->getRegions())
        for (auto &block : region)
          for (Type type : block.getArgumentTypes())
            if (!type.isInteger(64) && failed(registry.add(type, item)))
              return WalkResult::interrupt();
      if (auto call = dyn_cast<gfir::CallOp>(item))
        calls.push_back(call);
      // A definition emits every Method, even one without a reachable
      // caller. Its body still needs storage for writes. Bound transactions
      // below raise this minimum to the actual maximum across instances.
      if (isa<gfir::WriteOp>(item))
        if (auto state = stateForAccess(def, item))
          plan.writers.try_emplace(state, 1u);
      if (auto child = dyn_cast<gfir::InstanceOp>(item)) {
        auto callee = item->getAttrOfType<FlatSymbolRefAttr>("callee");
        auto found = model.bySymbol.find(callee.getValue());
        if (found != model.bySymbol.end()) {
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
    if (walk.wasInterrupted() || failed(bindModule(model, index, def, calls)))
      return failure();
  }
  const auto &analysis = *program.transactions;
  for (auto &[key, state] : analysis.states) {
    auto &capacity = plan.writers[key.second];
    capacity = std::max(capacity, unsigned(state.writers.size()));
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
  out << R"cpp(
#include <gfsim/rule_frame.h>
#include <gfsim/wire.h>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <tuple>
#include <utility>
namespace pyc_model {
struct Unavailable {};
template<class F> bool take(F predicate) {
    try { return predicate(); }
    catch (const Unavailable&) { return false; }
}
// assign executes immediately at the statically scheduled point. read never
// traverses dependencies. An unused arm cannot fail its enclosing Rule.
template<class T> struct Computed {
    std::optional<T> value;
    template<class F> void assign(F expression) {
        try { value.emplace(expression()); }
        catch (const Unavailable&) { value.reset(); }
    }
    const T& read() const {
        if (value) return *value;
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
    if (!isa<ac::StructType>(entry.type))
      continue;
    auto [ns, name] = StringRef(entry.cpp).rsplit("::");
    if (!ns.empty())
      out << "namespace " << ns.drop_front(2) << " {\n";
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
