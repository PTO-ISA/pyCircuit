#include "CppWorkOutlining.h"
#include "FinalCppNames.h"
#include "HardwareEmitCommon.h"
#include "HardwareEmitCppChecks.h"
#include "pycircuit/Dialect/ACIR/HardwareClockSources.h"
#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/DenseSet.h"
#include "llvm/ADT/StringSet.h"
#include "llvm/ADT/ScopeExit.h"
#include "llvm/ADT/StringExtras.h"
#include "llvm/ADT/StringMap.h"
#include "llvm/ADT/StringSwitch.h"
#include <array>
#include <deque>
#include <set>
#include <tuple>
using namespace mlir;
namespace acir::compiler {
namespace {
using Path = ac::FieldPath;
ArrayRef<StringRef> queuePinNames(bool output) {
  static const StringRef inputs[] = {"clk", "rst", "in_valid", "in_data",
                                     "out_ready"};
  static const StringRef outputs[] = {"ready", "valid", "data",
                                      "local_capacity"};
  return output ? ArrayRef<StringRef>(outputs) : ArrayRef<StringRef>(inputs);
}
bool isQueue(Operation *op) {
  auto instance = dyn_cast_or_null<ac::InstanceOp>(op);
  return instance && ac::isQueueInstance(instance);
}
StringRef ownerPrefix(Operation *op) {
  return isQueue(op) ? "pyc_queue_" : "pyc_instance_";
}
FailureOr<std::string> queueKernelType(HardwareEmitContext &ctx,
                                       ac::InstanceOp queue,
                                       const ac::HardwareBindings &bindings) {
  auto config = ac::getQueueConfiguration(queue);
  if (failed(config))
    return failure();
  auto payload = ctx.cppType(queue.getInputs()[3].getType(), bindings, queue);
  auto depth = ctx.staticValue(config->getAs<ac::StaticExprAttr>("depth"),
                               bindings, queue);
  auto latency = ctx.unsignedStaticValue(
      config->getAs<ac::StaticExprAttr>("availability_latency"), queue,
      false, bindings);
  if (failed(payload) || failed(depth) || failed(latency))
    return failure();
  StringRef policy = config->getAs<StringAttr>("ready_policy").getValue() == "local_occupancy"
                         ? "LocalOccupancy"
                         : "DownstreamPop";
  return "gfsim::fifo_kernel<" + *payload + ", " + *depth +
         ", gfsim::QueueReadyPolicy::" + policy.str() + ", " + *latency + ">";
}
struct Scope {
  ac::ModuleOp definition;
  ac::HardwareBindings bindings;
  Scope *parent = nullptr;
  Operation *occurrence = nullptr;
  std::string object, count;
  // Pure map regions reuse the same plane emitter with additional lanes.
  Scope *regionParent = nullptr;
  ac::TableMapOp regionMap;
};
struct Node {
  Scope *scope;
  Value value;
  Path path;
  std::string name;
};
struct Leaf {
  Scope *scope;
  Operation *op;
  ac::HardwareBindings bindings;
  std::string prefix, count, kernel;
  bool sampled = false;
  bool readComputed = false;
  std::array<bool, 4> queueRead{};
};
class WorkEmitter {
public:
  WorkEmitter(HardwareEmitContext &context, ac::ModuleOp definition,
              raw_ostream &stream, bool resetting = false,
              CppWorkOutlining *outline = nullptr, bool probeSize = false,
              bool known = false)
      : ctx(context), out(stream), resetting(resetting), outline(outline),
        probeSize(probeSize), known(known) {
    ac::HardwareBindings b;
    b.owner = definition;
    scopes.push_back({definition, b, nullptr, nullptr, "this->", "pyc_count"});
  }
  bool needsOutlining() const { return exceededSize; }
  std::string knownGuard() const {
    return llvm::join(knownConditions.begin(), knownConditions.end(), " && ");
  }
  LogicalResult settle() {
    if (failed(collect(scopes.front())))
      return failure();
    for (auto &scope : scopes)
      if (failed(outputs(scope)))
        return failure();
    return success();
  }
  // IR use counts precede flattened port and field forwarding. Schedule once
  // with named planes to discover shared producers before deciding to inline.
  static FailureOr<std::string>
  emitOutlined(HardwareEmitContext &ctx, ac::ModuleOp definition,
               CppWorkOutlining &outline, bool known = false) {
    llvm::DenseSet<Value> shared;
    llvm::raw_null_ostream discard;
    WorkEmitter plan(ctx, definition, discard, false, nullptr, false, known);
    plan.sharedScalars = &shared;
    if (failed(plan.run()))
      return failure();
    WorkEmitter emit(ctx, definition, outline.stream, false, &outline, false,
                     known);
    emit.sharedScalars = &shared;
    if (failed(emit.run()))
      return failure();
    return emit.knownGuard();
  }
  LogicalResult run() {
    if (failed(collect(scopes.front())))
      return failure();
    if (resetting) {
      for (auto &leaf : storage) {
        StringRef kind = ctx.analysis.getPrimitiveKind(leaf.bindings.owner);
        if (kind == "dff" || kind == "dffe") {
          auto policy = ac::getRegisterPolicy(leaf.op);
          if (failed(policy))
            return failure();
          if (policy->hasInitial) {
            unsigned index = kind == "dff" ? 3 : 4;
            auto init = emit(*leaf.scope, leaf.op->getOperand(index));
            if (failed(init) ||
                failed(setPort(*leaf.scope, leaf.op, index, {}, *init)))
              return failure();
          }
        }
        auto inputs = kernelInputs(leaf, "pyc_lane");
        auto outputs = kernelOutputs(leaf, "pyc_lane");
        if (failed(inputs) || failed(outputs))
          return failure();
        out << "    " << leaf.prefix
            << "state->reset([&](std::size_t pyc_lane) noexcept { return "
            << *inputs << "; });\n";
      }
      return success();
    }
    const auto *clockPlan = ctx.causalClocks();
    const bool causal =
        clockPlan && llvm::any_of(clockPlan->occurrences, [&](const auto &owner) {
          return owner.definition == scopes.front().definition;
        });
    const unsigned splitDepth = HardwareEmitContext::parallelDepth();
    const unsigned moduleLevel = ctx.parallelLevel(scopes.front().definition);
    const bool splitAllowed = splitDepth > 0 && moduleLevel < splitDepth;
    // With a depth budget, levels at or below the frontier stay inline; without
    // one the historical causal-based delegation is unchanged.
    if (splitDepth == 0 ? !causal : splitAllowed) {
      auto partitions =
          ctx.analysis.getIndependentWorkSubtrees(scopes.front().definition);
      if (failed(partitions))
        return failure();
      delegated = std::move(*partitions);
    }
    // Only root inputs and stable register outputs can be borrowed by the
    // known-value plan. Other owners may publish new values during Work.
    if (known &&
        (!delegated.empty() || llvm::any_of(storage, [&](const Leaf &leaf) {
          StringRef kind = ctx.analysis.getPrimitiveKind(leaf.bindings.owner);
          return kind != "dff" && kind != "dffe";
        })))
      return failure();
    // Prepare immutable task inputs through the existing pure SSA schedule.
    // Self-feedback reads temporal outputs; no leaf Work runs in this step.
    for (Operation *task : delegated)
      for (auto [port, value] : llvm::enumerate(task->getOperands())) {
        auto input = emit(scopes.front(), value);
        if (failed(input) ||
            failed(setPort(scopes.front(), task, port, {}, *input)))
          return failure();
      }
    if (!delegated.empty()) {
      // Longest-processing-time first: the heaviest subtrees start before the
      // pool drains the light ones, so no single task lands after the batch.
      SmallVector<Operation *> ordered(delegated.begin(), delegated.end());
      if (splitDepth > 0)
        llvm::stable_sort(ordered, [&](Operation *left, Operation *right) {
          return taskCost(left, scopes.front()) > taskCost(right, scopes.front());
        });
      const bool modulePool = splitDepth > 0;
      statement();
      out << "    std::array<gfsim::WorkItem, " << ordered.size()
          << "> pyc_tasks{{\n";
      for (Operation *task : ordered) {
        auto child = id(
            task->getAttrOfType<StringAttr>("instance_name").getValue(), task);
        if (failed(child))
          return failure();
        auto member = "pyc_instance_" + *child;
        out << "      {" << member << ".get(), +[](void *instance) { "
            << "static_cast<typename decltype(" << member
            << ")::element_type *>(instance)->Work(); }},\n";
      }
      out << "    }};\n";
      if (modulePool)
        out << "    if (pyc_module_pool::instance().workers() > 1) "
               "pyc_module_pool::instance().run(pyc_tasks);\n    else ";
      else
        out << "    ";
      out << "if (pyc_work_executor_) pyc_work_executor_->run(pyc_tasks);\n"
             "    else for (auto task : pyc_tasks) task.work(task.instance);\n";
      statement();
    }
    tasksFinished = true;
    if (failed(outputs(scopes.front())))
      return failure();
    for (auto &leaf : storage) {
      if (isDelegated(*leaf.scope))
        continue;
      if (failed(sample(leaf)))
        return failure();
      statement();
    }
    // Check-only roots use the same memoized SSA/old-Q evaluation as outputs
    // and storage pins. Flattened child scopes capture their own lane planes.
    for (auto &scope : scopes)
      if (!isDelegated(scope) &&
          failed(emitCppCheckCapture(
              ctx, scope.definition, scope.object, scope.count,
              [&](Value value) { return emit(scope, value); }, out)))
        return failure();
    // Native observations stage into the system-owned slots inside Work, so
    // `SimSystem::Precommit(cycle_)`/`Xfer(cycle_ + 1)` publish exactly the
    // epoch that evaluated them. A subtree that observes is never delegated
    // (`HardwareWorkPartition::hasWorkDependentRead`), so every observed scope
    // is emitted on this in-order path.
    for (auto &scope : scopes)
      if (!isDelegated(scope) &&
          failed(cppObservationStaging(
              ctx, scope.definition, scope.bindings, scope.object, scope.count,
              [&](Value value) { return emit(scope, value); }, out)))
        return failure();
    statement();
    return success();
  }

private:
  static constexpr StringRef knownApi = "gfsim::detail::known_work::";
  std::string valueApi() const {
    return known ? knownApi.str() : std::string("gfsim::");
  }
  std::string wordType(StringRef width) const {
    return valueApi() + (known ? "Word<" : "FourState<") + width.str() + ">";
  }
  std::string wireType(StringRef payload) const {
    return valueApi() + (known ? "Wire<" : "wire<") + payload.str() + ">";
  }
  void statement() {
    if (outline)
      outline->finishStatement();
  }
  std::string planeDeclaration(StringRef type, StringRef name) {
    if (outline)
      return outline->plane(type, name).value;
    out << "    " << type << " " << name << ";\n";
    return name.str();
  }
  bool isDelegated(Scope &scope) const {
    for (Scope *current = &scope; current->parent; current = current->parent)
      if (current->parent == &scopes.front())
        return llvm::is_contained(delegated, current->occurrence);
    return false;
  }
  // Table axes are lane planes: an operation over a table emits one step per
  // element, so unresolved (symbolic) axes contribute a single step.
  uint64_t tableLanes(Type type, const ac::HardwareBindings &bindings,
                      Operation *site) {
    uint64_t lanes = 1;
    for (auto table = dyn_cast<ac::TableType>(type); table;
         table = dyn_cast<ac::TableType>(table.getElementType()))
      for (Attribute axis : table.getShape()) {
        Attribute value = axis;
        if (auto expression = dyn_cast<ac::StaticExprAttr>(axis)) {
          auto evaluated = ctx.analysis.evaluateStatic(expression, bindings, site);
          if (failed(evaluated))
            continue;
          value = *evaluated;
        }
        if (auto integer = dyn_cast<IntegerAttr>(value))
          lanes *= integer.getInt();
        else if (auto integer = dyn_cast<ac::MathIntAttr>(value)) {
          llvm::APInt parsed;
          if (!integer.getCanonicalValue().getAsInteger(10, parsed) &&
              !parsed.isNegative() && parsed.getActiveBits() <= 63)
            lanes *= parsed.getZExtValue();
        }
      }
    return lanes;
  }
  uint64_t operationLanes(Operation &op, const ac::HardwareBindings &bindings) {
    uint64_t lanes = 1;
    for (Type type : op.getResultTypes())
      lanes = std::max(lanes, tableLanes(type, bindings, &op));
    for (Type type : op.getOperandTypes())
      lanes = std::max(lanes, tableLanes(type, bindings, &op));
    return lanes;
  }
  // Estimated dynamic Work steps: an operation counts once per lane of every
  // enclosing collection and a child definition repeats that body per lane.
  uint64_t subtreeCost(Region &region, const ac::HardwareBindings &bindings,
                       uint64_t multiplicity,
                       SmallVectorImpl<Operation *> &active) {
    uint64_t cost = 0;
    for (Block &block : region)
      for (Operation &op : block) {
        const uint64_t lanes = operationLanes(op, bindings);
        cost += multiplicity * lanes;
        if (isa<ac::InstanceOp, ac::CollectionOp>(op)) {
          uint64_t children = 1;
          if (auto collection = dyn_cast<ac::CollectionOp>(op)) {
            auto extents = ctx.analysis.resolveShape(collection.getShape(),
                                                     bindings, &op);
            if (failed(extents))
              continue;
            for (uint64_t extent : *extents)
              children *= extent;
          }
          auto child =
              isa<ac::InstanceOp>(op)
                  ? ctx.analysis.bindInstance(cast<ac::InstanceOp>(op), bindings)
                  : ctx.analysis.bindInstance(cast<ac::CollectionOp>(op),
                                              bindings);
          if (failed(child))
            continue;
          auto *callee =
              isa<ac::InstanceOp>(op)
                  ? ctx.analysis.resolveCallee(cast<ac::InstanceOp>(op))
                  : ctx.analysis.resolveCallee(cast<ac::CollectionOp>(op));
          if (callee && callee->getNumRegions() != 0 &&
              !llvm::is_contained(active, callee)) {
            active.push_back(callee);
            cost += subtreeCost(callee->getRegion(0), *child,
                                multiplicity * children, active);
            active.pop_back();
          }
          continue;
        }
        for (Region &nested : op.getRegions())
          cost += subtreeCost(nested, bindings, multiplicity * lanes, active);
      }
    return cost;
  }
  // A cost is definition-local, so one family of instances walks its body once.
  // A Collection task keeps its elements together, so its body repeats once per
  // lane; missing that would rank the whole family as zero-cost work.
  uint64_t taskCost(Operation *task, Scope &root) {
    auto instance = dyn_cast<ac::InstanceOp>(task);
    auto collection = dyn_cast<ac::CollectionOp>(task);
    if (!instance && !collection)
      return 0;
    auto *callee = instance ? ctx.analysis.resolveCallee(instance)
                            : ctx.analysis.resolveCallee(collection);
    if (!callee || callee->getNumRegions() == 0)
      return 0;
    if (instance) {
      auto cached = costs.find(callee);
      if (cached != costs.end())
        return cached->second;
    }
    uint64_t children = 1;
    if (collection) {
      auto extents = ctx.analysis.resolveShape(collection.getShape(),
                                               root.bindings, task);
      if (failed(extents))
        return 0;
      for (uint64_t extent : *extents)
        children *= extent;
    }
    uint64_t cost = 0;
    auto bindings =
        instance ? ctx.analysis.bindInstance(instance, root.bindings)
                 : ctx.analysis.bindInstance(collection, root.bindings);
    if (succeeded(bindings)) {
      SmallVector<Operation *, 8> active{callee};
      cost = subtreeCost(callee->getRegion(0), *bindings, children, active);
    }
    if (instance)
      costs[callee] = cost;
    return cost;
  }
  FailureOr<std::string> id(StringRef raw, Operation *site) {
    return legalizeIdentifier(raw, [&] { return site->emitOpError(); });
  }
  FailureOr<Type> type(Type t, Scope &s, Operation *site) {
    return ctx.analysis.resolveType(t, s.bindings, site);
  }
  FailureOr<std::string> payload(Type t, Scope &s, Operation *site) {
    auto r = type(t, s, site);
    if (failed(r))
      return failure();
    return ctx.cppType(*r, s.bindings, site);
  }
  FailureOr<std::string> width(Type t, Scope &s, Operation *site) {
    auto p = payload(t, s, site);
    if (failed(p))
      return failure();
    return "gfsim::hardware_traits<" + *p + ">::width";
  }
  // Field planes follow the runtime's contiguous Table axes. Tables crossed
  // after a Struct field contribute lane multiplicity and packed strides.
  struct FieldPlane {
    Type element;
    std::string count = "1", innerCount = "1", baseOffset = "0";
    SmallVector<std::pair<std::string, std::string>> tables;
    std::string low(StringRef ordinal) const {
      std::string result = baseOffset;
      for (size_t i = 0; i < tables.size(); ++i) {
        std::string suffix = "1";
        for (size_t j = i + 1; j < tables.size(); ++j)
          suffix += " * (" + tables[j].first + ")";
        result += " + ((" + tables[i].first + ") - 1 - ((" +
                  ordinal.str() + " / (" + suffix + ")) % (" +
                  tables[i].first + "))) * (" + tables[i].second + ")";
      }
      return result;
    }
    std::string source(StringRef ordinal) const {
      return "(" + ordinal.str() + " / (" + innerCount + "))";
    }
  };
  FailureOr<FieldPlane> fieldPlane(Type t, ArrayRef<StringAttr> path, Scope &s,
                                   Operation *site) {
    auto resolved = type(t, s, site);
    if (failed(resolved))
      return failure();
    t = *resolved;
    FieldPlane result;
    // Runtime Tables flatten every contiguous Table axis into physical lanes.
    // A Table reached after a Struct field instead lives in that packed pin.
    while (auto table = dyn_cast<ac::TableType>(t)) {
      auto n = ctx.shapeSize(table.getShape(), site, false, s.bindings);
      if (failed(n))
        return failure();
      result.count += " * (" + *n + ")";
      t = table.getElementType();
    }
    auto unwrap = [&]() -> LogicalResult {
      auto r = type(t, s, site);
      if (failed(r))
        return failure();
      t = *r;
      while (auto table = dyn_cast<ac::TableType>(t)) {
        auto n = ctx.shapeSize(table.getShape(), site, false, s.bindings);
        auto w = width(table.getElementType(), s, site);
        if (failed(n) || failed(w))
          return failure();
        result.count += " * (" + *n + ")";
        result.innerCount += " * (" + *n + ")";
        result.tables.push_back({*n, *w});
        t = table.getElementType();
      }
      return success();
    };
    for (auto name : path) {
      if (failed(unwrap()))
        return failure();
      auto record = dyn_cast<ac::StructType>(t);
      auto declaration = record ? ctx.analysis.lookupStruct(record)
                                : ac::StructOp();
      if (!declaration)
        return site->emitOpError() << "field plan projects non-struct payload";
      bool after = false;
      Type selected;
      for (auto raw : declaration.getFields()) {
        auto field = cast<DictionaryAttr>(raw);
        auto ft = field.getAs<TypeAttr>("type").getValue();
        if (after) {
          auto w = width(ft, s, site);
          if (failed(w))
            return failure();
          result.baseOffset += " + (" + *w + ")";
        }
        if (field.getAs<StringAttr>("name") == name) {
          selected = ft;
          after = true;
        }
      }
      if (!selected)
        return site->emitOpError() << "unknown field in C++ work plan";
      t = selected;
    }
    if (failed(unwrap()))
      return failure();
    result.element = t;
    return result;
  }
  FailureOr<Type> fieldType(Type t, ArrayRef<StringAttr> path, Scope &s,
                            Operation *site) {
    auto plan = fieldPlane(t, path, s, site);
    if (failed(plan))
      return failure();
    return plan->element;
  }
  FailureOr<std::string> cardinality(Type t, Scope &s, Operation *site) {
    auto r = type(t, s, site);
    if (failed(r))
      return failure();
    if (auto table = dyn_cast<ac::TableType>(*r))
      return ctx.shapeSize(table.getShape(), site, false, s.bindings);
    return std::string("1");
  }
  FailureOr<std::string> planeCount(Type t, Scope &s, Operation *site,
                                     Path path = {}) {
    auto plan = fieldPlane(t, path, s, site);
    if (failed(plan))
      return failure();
    return "(" + s.count + " * (" + plan->count + "))";
  }
  FailureOr<std::string> planeType(Type t, Scope &s, Path path,
                                   Operation *site) {
    auto e = fieldType(t, path, s, site);
    auto n = planeCount(t, s, site, path);
    if (failed(e) || failed(n))
      return failure();
    auto p = payload(*e, s, site);
    if (failed(p))
      return failure();
    return wireType("gfsim::table<" + *p + ", " + *n + ">");
  }
  Scope *childScope(Scope &parent, Operation *op) {
    for (auto &s : scopes)
      if (s.parent == &parent && s.occurrence == op)
        return &s;
    return nullptr;
  }
  FailureOr<ac::HardwareBindings> bind(Operation *op, Scope &s) {
    return isa<ac::InstanceOp>(op)
               ? ctx.analysis.bindInstance(cast<ac::InstanceOp>(op), s.bindings)
               : ctx.analysis.bindInstance(cast<ac::CollectionOp>(op),
                                           s.bindings);
  }
  LogicalResult collect(Scope &s) {
    for (Operation &op : s.definition.getBody().front())
      if (isa<ac::InstanceOp, ac::CollectionOp>(op)) {
        auto name =
            id(op.getAttrOfType<StringAttr>("instance_name").getValue(), &op);
        auto b = bind(&op, s);
        if (failed(name) || failed(b))
          return failure();
        std::string count = s.count;
        if (auto c = dyn_cast<ac::CollectionOp>(op)) {
          auto n = ctx.shapeSize(c.getShape(), &op, false, s.bindings);
          if (failed(n))
            return failure();
          count = "(" + count + " * (" + *n + "))";
        }
        if (isQueue(&op) ||
            !ctx.analysis.getPrimitiveKind(b->owner).empty()) {
          auto kernel = isQueue(&op)
                            ? queueKernelType(ctx, cast<ac::InstanceOp>(op),
                                              s.bindings)
                            : ctx.cppBoundModuleType(b->owner, *b, &op, true);
          if (failed(kernel))
            return failure();
          storage.push_back({&s, &op, *b,
                             s.object + ownerPrefix(&op).str() + *name + "_",
                             count, *kernel, false});
        } else {
          scopes.push_back({cast<ac::ModuleOp>(b->owner), *b, &s, &op,
                            s.object + "pyc_instance_" + *name + "->", count});
          if (failed(collect(scopes.back())))
            return failure();
        }
      }
    return success();
  }
  FailureOr<std::string> pinName(Operation *op, unsigned port, bool output) {
    if (isQueue(op))
      return id(queuePinNames(output)[port], op);
    auto *callee = ctx.analysis.lookupDefinition(
        op->getAttrOfType<FlatSymbolRefAttr>("callee").getValue());
    return id(
        cast<StringAttr>(callee->getAttrOfType<ArrayAttr>(
                             output ? "output_names" : "input_names")[port])
            .getValue(),
        op);
  }
  FailureOr<std::string> pinObject(Scope &s, Operation *op, unsigned port,
                                   bool output) {
    auto name =
        id(op->getAttrOfType<StringAttr>("instance_name").getValue(), op);
    auto pin = pinName(op, port, output);
    if (failed(name) || failed(pin))
      return failure();
    auto b = bind(op, s);
    if (failed(b))
      return failure();
    return s.object + ownerPrefix(op).str() + *name +
           (!isQueue(op) &&
                    ctx.analysis.getPrimitiveKind(b->owner).empty()
                ? "->"
                : "_") +
           *pin;
  }
  LogicalResult setPort(Scope &s, Operation *op, unsigned port, Path path,
                        StringRef value) {
    auto target = pinObject(s, op, port, false);
    if (failed(target))
      return failure();
    auto plan = fieldPlane(op->getOperand(port).getType(), path, s, op);
    auto count = planeCount(op->getOperand(port).getType(), s, op, path);
    if (failed(plan) || failed(count))
      return failure();
    if (path.empty() && plan->tables.empty())
      out << "    for (std::size_t pyc_pin = 0; pyc_pin < " << *count
          << "; ++pyc_pin) " << *target << ".element(pyc_pin) = " << value
          << ".element(pyc_pin);\n";
    else if (known)
      return failure();
    else
      out << "    for (std::size_t pyc_pin = 0; pyc_pin < " << *count
          << "; ++pyc_pin) " << *target << ".element("
          << plan->source("pyc_pin") << ").assignSlice("
          << plan->low("pyc_pin") << ", " << value
          << ".element(pyc_pin).packed());\n";
    return success();
  }
  FailureOr<std::string> kernelInputs(Leaf &leaf, StringRef lane) {
    if (isQueue(leaf.op)) {
      SmallVector<std::string> pins;
      for (auto [index, name] : llvm::enumerate(queuePinNames(false)))
        pins.push_back(leaf.prefix +
                       (index == 3
                            ? "input_tokens[" + lane.str() + "]"
                            : name.str() + ".element(" + lane.str() + ")"));
      if (!resetting)
        pins[1] = ctx.cppReset(pins[1]);
      return "typename " + leaf.kernel + "::Inputs{" + join(pins, ", ") + "}";
    }
    auto names = leaf.bindings.owner->getAttrOfType<ArrayAttr>("input_names");
    StringRef kind = ctx.analysis.getPrimitiveKind(leaf.bindings.owner);
    SmallVector<std::string> pins;
    for (auto raw : names) {
      auto name = id(cast<StringAttr>(raw).getValue(), leaf.op);
      if (failed(name))
        return failure();
      pins.push_back(leaf.prefix + *name + ".element(" + lane.str() + ")");
    }
    // Canonical primitive contracts place reset at ordinal one. Ordinary
    // module connections retain raw pins; only the kernel consumes this view.
    // Host Reset does not sample physical reset. Its accessor returns borrowed
    // inputs, so retain persistent pin references rather than a temporary view.
    bool policyRegister = false;
    if (kind == "dff" || kind == "dffe") {
      auto contract = ac::getRegisterContract(leaf.bindings.owner);
      if (failed(contract))
        return failure();
      if (*contract == 3)
        pins.back() = "&" + pins.back();
      policyRegister = *contract == 3;
      if (policyRegister) {
        auto policy = ctx.cppRegisterPolicy(leaf.op);
        if (failed(policy))
          return failure();
        pins.append(*policy);
      }
    }
    if (!resetting && !policyRegister)
      pins[1] = ctx.cppReset(pins[1]);
    if (kind == "sync_mem")
      pins = {pins[0],
              pins[1],
              "{&" + pins[2] + "}",
              "{&" + pins[3] + "}",
              pins[4],
              pins[5],
              pins[6],
              pins[7]};
    else if (kind == "sync_mem_dp")
      pins = {pins[0],
              pins[1],
              "{&" + pins[2] + ", &" + pins[4] + "}",
              "{&" + pins[3] + ", &" + pins[5] + "}",
              pins[6],
              pins[7],
              pins[8],
              pins[9]};
    return "typename " + leaf.kernel + "::Inputs{" + join(pins, ", ") + "}";
  }
  FailureOr<std::string> kernelOutputs(Leaf &leaf, StringRef lane) {
    if (isQueue(leaf.op))
      return "typename " + leaf.kernel + "::Outputs{" + leaf.prefix +
             "ready.element(" + lane.str() + "), " + leaf.prefix +
             "valid.element(" + lane.str() + "), " + leaf.prefix +
             "output_tokens[" + lane.str() + "]}";
    SmallVector<std::string> pins;
    for (auto raw :
         leaf.bindings.owner->getAttrOfType<ArrayAttr>("output_names")) {
      auto name = id(cast<StringAttr>(raw).getValue(), leaf.op);
      if (failed(name))
        return failure();
      pins.push_back(leaf.prefix + *name + ".element(" + lane.str() + ")");
    }
    StringRef kind = ctx.analysis.getPrimitiveKind(leaf.bindings.owner);
    if (kind == "sync_mem" || kind == "sync_mem_dp") {
      unsigned reads = kind == "sync_mem_dp" ? 2 : 1;
      if (pins.size() != 2 * reads)
        return leaf.op->emitOpError()
               << "synchronous memory output layout mismatch";
      for (auto &pin : pins)
        pin = "&" + pin;
      return "typename " + leaf.kernel + "::Outputs{{" +
             join(ArrayRef<std::string>(pins).take_front(reads), ", ") + "}, {" +
             join(ArrayRef<std::string>(pins).drop_front(reads), ", ") + "}}";
    }
    return "typename " + leaf.kernel + "::Outputs{" + join(pins, ", ") + "}";
  }
  LogicalResult queueTokenCopy(Leaf &leaf, bool gather) {
    Type payloadType = leaf.op->getOperand(3).getType();
    auto t = type(payloadType, *leaf.scope, leaf.op);
    auto plan = fieldPlane(payloadType, {}, *leaf.scope, leaf.op);
    if (failed(t) || failed(plan))
      return failure();
    std::string token =
        leaf.prefix + (gather ? "input_tokens" : "output_tokens");
    std::string plane = leaf.prefix + (gather ? "in_data" : "data");
    out << "    for (std::size_t pyc_queue_lane = 0; pyc_queue_lane < "
        << leaf.count << "; ++pyc_queue_lane) {\n";
    if (isa<ac::TableType>(*t)) {
      out << "      for (std::size_t pyc_token_element = 0; pyc_token_element "
             "< ("
          << plan->count << "); ++pyc_token_element) ";
      token += "[pyc_queue_lane].element(pyc_token_element)";
      plane += ".element(pyc_queue_lane * (" + plan->count +
               ") + pyc_token_element)";
    } else {
      out << "      ";
      token += "[pyc_queue_lane]";
      plane += ".element(pyc_queue_lane)";
    }
    out << (gather ? token : plane) << " = " << (gather ? plane : token)
        << ";\n    }\n";
    return success();
  }
  LogicalResult sample(Leaf &leaf) {
    if (leaf.sampled)
      return success();
    if (resetting)
      return leaf.op->emitOpError()
             << "reset init requires asynchronous memory read; pure leaf read "
                "kernel is required";
    for (auto [i, v] : llvm::enumerate(leaf.op->getOperands())) {
      auto text = emit(*leaf.scope, v);
      if (failed(text) || failed(setPort(*leaf.scope, leaf.op, i, {}, *text)))
        return failure();
    }
    if (isQueue(leaf.op) && failed(queueTokenCopy(leaf, true)))
      return failure();
    auto in = kernelInputs(leaf, "pyc_lane"),
         q = kernelOutputs(leaf, "pyc_lane");
    if (failed(in) || failed(q))
      return failure();
    out << "    for (std::size_t pyc_lane = 0; pyc_lane < " << leaf.count
        << "; ++pyc_lane) " << leaf.prefix << "state->work(pyc_lane, " << *in
        << ", " << *q << ");\n";
    leaf.sampled = true;
    if (ctx.analysis.getPrimitiveKind(leaf.bindings.owner) == "byte_mem")
      leaf.readComputed = true;
    return success();
  }
  std::string name() { return "pyc_value_" + std::to_string(nextName++); }
  void memoize(Scope &s, Value v, Path p, std::string text) {
    memo.push_back({&s, v, p, std::move(text)});
  }
  FailureOr<std::string> emit(Scope &s, Value v, Path path = {}) {
    if (probeSize && out.tell() > CppWorkOutlining::outlineTriggerBytes) {
      exceededSize = true;
      return failure();
    }
    // Callers finish their generated C++ block before requesting another
    // value. Capture that code even when this request hits the memo.
    statement();
    for (auto &n : memo)
      if (n.scope == &s && n.value == v && n.path == path) {
        recordReuse(n.name);
        return n.name;
      }
    for (auto &n : active)
      if (n.scope == &s && n.value == v && n.path == path)
        return s.definition.emitOpError()
               << "static field schedule has an unresolved cycle";
    active.push_back({&s, v, path, {}});
    llvm::scope_exit cleanup([&] { active.pop_back(); });
    auto selected =
        fieldType(v.getType(), path, s,
                  v.getDefiningOp() ? v.getDefiningOp() : s.definition);
    if (failed(selected))
      return failure();
    FailureOr<std::string> result = failure();
    if (isa<ac::StructType>(*selected)) {
      auto leaves =
          ctx.analysis.getFieldPaths(*selected, s.bindings, s.definition);
      auto temp = declarePlane(s, v, path);
      auto count = planeCount(v.getType(), s, s.definition, path);
      if (failed(leaves) || failed(temp) || failed(count))
        return failure();
      for (auto suffix : *leaves) {
        Path full = path;
        llvm::append_range(full, suffix);
        auto field = emit(s, v, full);
        auto relative = fieldPlane(*selected, suffix, s, s.definition);
        if (failed(field) || failed(relative))
          return failure();
        out << "    for (std::size_t pyc_lane = 0; pyc_lane < " << *count
            << "; ++pyc_lane) for (std::size_t pyc_field = 0; pyc_field < ("
            << relative->count << "); ++pyc_field) " << *temp
            << ".element(pyc_lane).assignSlice("
            << relative->low("pyc_field") << ", " << *field
            << ".element(pyc_lane * (" << relative->count
            << ") + pyc_field).packed());\n";
      }
      result = *temp;
    } else
      result = build(s, v, path);
    if (failed(result))
      return failure();
    memoize(s, v, path, *result);
    statement();
    return *result;
  }
  FailureOr<std::string> projectPlane(Scope &s, Value v, Path path,
                                      StringRef source) {
    auto plan = fieldPlane(v.getType(), path, s, s.definition);
    if (failed(plan))
      return failure();
    if (known)
      knownConditions.insert(source.str() + ".isFullyKnown()");
    if (path.empty() && plan->tables.empty())
      return known ? knownApi.str() + "BorrowedPlane{" + source.str() + "}"
                   : source.str();
    auto t = planeType(v.getType(), s, path,
                       v.getDefiningOp() ? v.getDefiningOp() : s.definition);
    auto w = width(plan->element, s, s.definition);
    auto count = planeCount(v.getType(), s, s.definition, path);
    auto p = payload(plan->element, s, s.definition);
    if (failed(t) || failed(w) || failed(count) || failed(p))
      return failure();
    auto result = planeDeclaration(*t, name());
    out << "    for (std::size_t pyc_lane = 0; pyc_lane < " << *count
        << "; ++pyc_lane) " << result << ".element(pyc_lane) = " << wireType(*p)
        << "::fromPacked(";
    if (known)
      out << wordType(*w) << "::known(";
    out << "gfsim::extract<" << *w << ">(" << source << ".element("
        << plan->source("pyc_lane") << ").packed()" << (known ? ".value()" : "")
        << ", " << plan->low("pyc_lane") << ")" << (known ? ")" : "") << ");\n";
    return result;
  }
  std::string knownInteger(ac::MathIntAttr integer, StringRef width) {
    llvm::APSInt n(integer.getCanonicalValue());
    unsigned wordCount = std::max(
        1u, n.getActiveBits() / 64 + unsigned(n.getActiveBits() % 64 != 0));
    SmallVector<std::string> words;
    for (unsigned i = 0; i < wordCount; ++i)
      words.push_back(std::to_string(n.getRawData()[i]) + "ULL");
    return wordType(width) + "::known(gfsim::Bits<" + width.str() + ">{" +
           join(words, ", ") + "})";
  }
  FailureOr<std::string> constant(ac::BitsConstantOp op, Scope &s) {
    auto w = width(op.getResult().getType(), s, op);
    if (failed(w))
      return failure();
    if (ctx.isClosedStatic(op.getValue(), s.bindings)) {
      auto raw = ctx.analysis.evaluateStatic(op.getValue(), s.bindings, op);
      if (failed(raw))
        return failure();
      auto integer = dyn_cast<ac::MathIntAttr>(*raw);
      if (!integer)
        return op.emitOpError() << "bits constant requires integer";
      return knownInteger(integer, *w);
    }
    auto literal =
        ctx.staticValue(cast<ac::StaticExprAttr>(op.getValue()), s.bindings, op);
    if (failed(literal))
      return failure();
    return wordType(*w) + "::known(pyc_bits<" + *w + ">(" + *literal + "))";
  }
  FailureOr<std::string> constant4(ac::BitsConstant4Op op, Scope &s) {
    auto w = width(op.getResult().getType(), s, op);
    if (failed(w))
      return failure();
    StringRef pattern = op.getPattern();
    llvm::APInt value(pattern.size(), 0), known(pattern.size(), 0),
        z(pattern.size(), 0);
    for (auto [index, symbol] : llvm::enumerate(pattern)) {
      unsigned bit = pattern.size() - 1 - index;
      if (symbol == '0' || symbol == '1')
        known.setBit(bit);
      if (symbol == '1')
        value.setBit(bit);
      if (symbol == 'z')
        z.setBit(bit);
    }
    auto bits = [&](const llvm::APInt &plane) {
      SmallVector<std::string> words;
      for (unsigned i = 0; i < plane.getNumWords(); ++i)
        words.push_back(std::to_string(plane.getRawData()[i]) + "ULL");
      return "gfsim::Bits<" + *w + ">{" + join(words, ", ") + "}";
    };
    return "gfsim::FourState<" + *w + ">::fromMasks(" + bits(value) + ", " +
           bits(known) + ", " + bits(z) + ")";
  }
  FailureOr<std::string>
  scalarExpression(Scope &s, Value value, Path path,
                   function_ref<FailureOr<std::string>(Value, Path)> operand) {
    Operation *op = value.getDefiningOp();
    if (!op)
      return failure();
    if (isa<ac::ValueZeroOp>(op)) {
      auto plan = fieldPlane(value.getType(), path, s, op);
      if (failed(plan))
        return failure();
      auto type = payload(plan->element, s, op);
      if (failed(type))
        return failure();
      auto width = "gfsim::hardware_traits<" + *type + ">::width";
      return wordType(width) + "::known(gfsim::Bits<" + width +
             ">{0})";
    }
    if (auto pattern = dyn_cast<ac::BitsConstant4Op>(op)) {
      if (known)
        return failure();
      return constant4(pattern, s);
    }
    if (auto constantOp = dyn_cast<ac::BitsConstantOp>(op))
      return constant(constantOp, s);
    if (auto create = dyn_cast<ac::EnumCreateOp>(op)) {
      auto definition =
          ctx.analysis.resolveEnum(create.getResult().getType(), op);
      if (failed(definition))
        return failure();
      for (const auto &member : definition->members)
        if (member.name == create.getMemberAttr())
          return knownInteger(member.code, std::to_string(definition->width));
      return op->emitOpError() << "unresolved enum member during C++ emission";
    }
    if (auto toBits = dyn_cast<ac::EnumToBitsOp>(op))
      return operand(toBits.getInput(), {});
    if (auto fromBits = dyn_cast<ac::EnumFromBitsOp>(op)) {
      auto raw = operand(fromBits.getInput(), {});
      if (failed(raw))
        return failure();
      if (cast<OpResult>(value).getResultNumber() == 0)
        return *raw;
      auto definition =
          ctx.analysis.resolveEnum(fromBits.getValue().getType(), op);
      if (failed(definition))
        return failure();
      SmallVector<std::string> membership;
      for (const auto &member : definition->members) {
        auto code =
            knownInteger(member.code, std::to_string(definition->width));
        membership.push_back(valueApi() +
                             "compare<gfsim::ComparePredicate::EQ>(" + *raw +
                             ", " + code + ")");
      }
      // Bound expression depth by log(member count), preserving the same
      // four-state EQ/OR function without repeatedly copying a growing prefix.
      while (membership.size() > 1) {
        SmallVector<std::string> combined;
        for (size_t i = 0; i < membership.size(); i += 2)
          if (i + 1 == membership.size())
            combined.push_back(std::move(membership[i]));
          else
            combined.push_back(valueApi() + "bit_or(" + membership[i] + ", " +
                               membership[i + 1] + ")");
        membership = std::move(combined);
      }
      return membership.front();
    }
    if (auto get = dyn_cast<ac::StructGetOp>(op)) {
      Path p{get.getFieldAttr()};
      llvm::append_range(p, path);
      return operand(get.getValue(), p);
    }
    if (auto create = dyn_cast<ac::StructCreateOp>(op)) {
      auto fields =
          ctx.analysis.lookupStruct(create.getResult().getType()).getFields();
      if (!path.empty())
        for (auto [i, raw] : llvm::enumerate(fields))
          if (cast<DictionaryAttr>(raw).getAs<StringAttr>("name") ==
              path.front())
            return operand(create.getValues()[i],
                           Path(path.begin() + 1, path.end()));
      std::string text;
      for (auto v : create.getValues()) {
        auto e = operand(v, {});
        if (failed(e))
          return failure();
        text =
            text.empty() ? *e : valueApi() + "concat(" + text + ", " + *e + ")";
      }
      return text;
    }
    if (auto merge = dyn_cast<ac::ValueMergeOp>(op)) {
      unsigned result = cast<OpResult>(value).getResultNumber();
      if (result) {
        std::string en = "pyc_work_bit<" + wordType("1") + ", false>()";
        for (auto guard : merge.getGuards()) {
          auto g = operand(guard, {});
          if (failed(g))
            return failure();
          en = valueApi() + "bit_or(" + en + ", " + *g + ")";
        }
        return en;
      }
      auto baseType = type(merge.getBase().getType(), s, op);
      if (failed(baseType))
        return failure();
      if (merge.getValues().empty())
        return operand(merge.getBase(), path);
      // Whole-Table merges use the same leaf planes as Tables elsewhere.
      // scalarPlane broadcasts the scalar guard across the Table's lanes.
      if (!path.empty() ||
          isa<ac::BitsType, ac::EnumType, ac::TypeParamType,
              ac::TableType>(*baseType)) {
        auto base = operand(merge.getBase(), path);
        if (failed(base))
          return failure();
        for (auto [i, raw] : llvm::enumerate(merge.getPaths())) {
          Path selected;
          for (auto n : cast<ArrayAttr>(raw))
            selected.push_back(cast<StringAttr>(n));
          if (selected.size() <= path.size() &&
              std::equal(selected.begin(), selected.end(), path.begin())) {
            auto g = operand(merge.getGuards()[i], {}),
                 candidate =
                     operand(merge.getValues()[i],
                             Path(path.begin() + selected.size(), path.end()));
            if (failed(g) || failed(candidate))
              return failure();
            if (*candidate == *base)
              return *base;
            return valueApi() + "select(" + *g + ", " + *candidate + ", " +
                   *base + ")";
          }
        }
        return *base;
      }
      auto leaves = ctx.analysis.getFieldPaths(value.getType(), s.bindings, op);
      if (failed(leaves))
        return failure();
      std::string text;
      for (auto p : *leaves) {
        auto e = scalarExpression(s, value, p, operand);
        if (failed(e))
          return failure();
        text =
            text.empty() ? *e : valueApi() + "concat(" + text + ", " + *e + ")";
      }
      return text;
    }
    if (auto require = dyn_cast<ac::ValueRequireOp>(op)) {
      // Payload retains source provenance, but is not evaluated by admission.
      auto available = operand(require.getAvailability(), {});
      auto path = operand(require.getPath(), {});
      if (failed(available) || failed(path))
        return failure();
      return valueApi() + "select(" + *path + ", " + *available +
             ", pyc_work_bit<" + wordType("1") + ", true>())";
    }
    auto w = width(value.getType(), s, op);
    if (failed(w))
      return failure();
    if (auto extract = dyn_cast<ac::BitsExtractOp>(op)) {
      auto low = ctx.staticValue(extract.getLow(), s.bindings, op);
      auto input = extract.getInput();
      if (failed(low))
        return failure();
      if (*low == "0") {
        auto inputWidth = width(input.getType(), s, op);
        if (failed(inputWidth))
          return failure();
        if (*inputWidth == *w)
          return operand(input, {});
      }
      // Request the original operands before scheduling a full-width shift.
      auto shift = input.getDefiningOp<ac::BitsBinaryOp>();
      if (shift && shift.getOpcode() == "lshr") {
        Value amount = shift.getRhs();
        if (auto extend = amount.getDefiningOp<ac::BitsResizeOp>();
            extend && extend.getMode() == "zext")
          amount = extend.getInput();
        auto row = operand(shift.getLhs(), {});
        auto offset = operand(amount, {});
        if (failed(row) || failed(offset))
          return failure();
        return valueApi() + "extract_lshr<" + *w + ">(" + *row + ", " +
               *offset + ", " + *low + ")";
      }
      auto source = operand(input, {});
      if (failed(source))
        return failure();
      return valueApi() + "extract<" + *w + ">(" + *source + ", " + *low + ")";
    }
    SmallVector<std::string> operands;
    for (auto v : op->getOperands()) {
      auto e = operand(v, {});
      if (failed(e))
        return failure();
      operands.push_back(*e);
    }
    if (isa<ac::BitsUnaryOp>(op))
      return valueApi() + "bit_not(" + operands[0] + ")";
    if (auto binary = dyn_cast<ac::BitsBinaryOp>(op)) {
      // Division and remainder may produce X for known operands.
      if (known &&
          (binary.getOpcode() == "udiv" || binary.getOpcode() == "urem"))
        return failure();
      auto opcode = llvm::StringSwitch<StringRef>(binary.getOpcode())
                        .Case("and", "bit_and")
                        .Case("or", "bit_or")
                        .Case("xor", "bit_xor")
                        .Default(binary.getOpcode());
      return valueApi() + opcode.str() + "(" + operands[0] + ", " +
             operands[1] + ")";
    }
    if (auto compare = dyn_cast<ac::BitsCompareOp>(op)) {
      auto predicate = llvm::StringSwitch<StringRef>(compare.getPredicate())
                           .Case("eq", "EQ")
                           .Case("ne", "NE")
                           .Case("case_eq", "CASE_EQ")
                           .Case("ult", "ULT")
                           .Case("ule", "ULE")
                           .Case("ugt", "UGT")
                           .Case("uge", "UGE")
                           .Case("slt", "SLT")
                           .Case("sle", "SLE")
                           .Case("sgt", "SGT")
                           .Case("sge", "SGE")
                           .Default("");
      return valueApi() +
             "compare<gfsim::ComparePredicate::" + predicate.str() + ">(" +
             operands[0] + ", " + operands[1] + ")";
    }
    if (isa<ac::BitsSelectOp>(op)) {
      if (operands[1] == operands[2])
        return operands[1];
      return valueApi() + "select(" + operands[0] + ", " + operands[1] + ", " +
             operands[2] + ")";
    }
    if (isa<ac::BitsConcatOp>(op)) {
      std::string text = operands[0];
      for (unsigned i = 1; i < operands.size(); ++i)
        text = valueApi() + "concat(" + text + ", " + operands[i] + ")";
      return text;
    }
    if (auto resize = dyn_cast<ac::BitsResizeOp>(op)) {
      auto mode = llvm::StringSwitch<StringRef>(resize.getMode())
                      .Case("trunc", "truncate")
                      .Case("zext", "zero_extend")
                      .Case("sext", "sign_extend")
                      .Default("");
      return valueApi() + mode.str() + "<" + *w + ">(" + operands[0] + ")";
    }
    return op->emitOpError() << "operation lacks scalar C++ hardware emission";
  }
  FailureOr<std::string> regionExpression(
      Scope &s, Region &region, Value result, Path path,
      function_ref<FailureOr<std::string>(BlockArgument, Path)> argument) {
    struct ScalarNode {
      Value value;
      Path path;
      std::string text;
    };
    SmallVector<ScalarNode> local;
    std::function<FailureOr<std::string>(Value, Path)> visit;
    visit = [&](Value v, Path p) -> FailureOr<std::string> {
      for (auto &n : local)
        if (n.value == v && n.path == p)
          return n.text;
      FailureOr<std::string> expr = failure();
      if (auto arg = dyn_cast<BlockArgument>(v)) {
        if (arg.getOwner() != &region.front())
          return failure();
        expr = argument(arg, p);
      } else
        expr = scalarExpression(s, v, p,
                                [&](Value x, Path q) { return visit(x, q); });
      if (failed(expr))
        return failure();
      auto temp = name();
      out << "      auto " << temp << " = " << *expr << ";\n";
      local.push_back({v, p, temp});
      return temp;
    };
    return visit(result, path);
  }
  using ConstantKey = std::tuple<Scope *, Value, ArrayAttr>;
  enum class ConstantState { Visiting, Constant, Dynamic };
  struct ConstantFrame {
    ConstantKey key;
    SmallVector<ConstantKey> dependencies;
    size_t next = 0;
    bool constant = true;
  };
  ConstantKey constantKey(Scope &s, Value value, ArrayRef<StringAttr> path) {
    SmallVector<Attribute> fields(path.begin(), path.end());
    return {&s, value, ArrayAttr::get(ctx.package.getContext(), fields)};
  }
  FailureOr<bool> constantLayoutClosed(Scope &s, Type current,
                                       ArrayRef<StringAttr> path,
                                       Operation *site) {
    size_t field = 0;
    while (true) {
      auto resolved = type(current, s, site);
      if (failed(resolved))
        return failure();
      current = *resolved;
      if (auto table = dyn_cast<ac::TableType>(current)) {
        for (Attribute raw : table.getShape())
          if (!ctx.isClosedStatic(cast<ac::StaticExprAttr>(raw), s.bindings))
            return false;
        current = table.getElementType();
        continue;
      }
      if (field == path.size()) {
        if (auto bits = dyn_cast<ac::BitsType>(current))
          return ctx.isClosedStatic(bits.getWidth(), s.bindings);
        // Nominal identity has been resolved above. Aggregate dependencies are
        // proved field-sensitively by the existing constructor operand graph.
        return isa<ac::StructType, ac::EnumType>(current);
      }
      auto record = dyn_cast<ac::StructType>(current);
      auto declaration =
          record ? ctx.analysis.lookupStruct(record) : ac::StructOp();
      if (!declaration)
        return site->emitOpError() << "constant field path requires a struct";
      Type selected;
      for (Attribute raw : declaration.getFields()) {
        auto candidate = cast<DictionaryAttr>(raw);
        if (candidate.getAs<StringAttr>("name") == path[field]) {
          selected = candidate.getAs<TypeAttr>("type").getValue();
          break;
        }
      }
      if (!selected)
        return site->emitOpError() << "unknown constant field path";
      current = selected;
      ++field;
    }
  }
  FailureOr<bool>
  constantDependencies(const ConstantKey &key,
                       SmallVectorImpl<ConstantKey> &dependencies) {
    auto &[scope, value, fields] = key;
    if (isa<BlockArgument>(value))
      return false;
    Operation *op = value.getDefiningOp();
    if (!op || scope->regionParent)
      return false;
    Path path;
    for (Attribute field : fields)
      path.push_back(cast<StringAttr>(field));
    auto closed = constantLayoutClosed(*scope, value.getType(), path, op);
    if (failed(closed) || !*closed)
      return closed;
    auto add = [&](Value input, Path requested) {
      dependencies.push_back(constantKey(*scope, input, requested));
    };
    if (auto literal = dyn_cast<ac::BitsConstantOp>(op))
      return path.empty() &&
             ctx.isClosedStatic(literal.getValue(), scope->bindings);
    if (isa<ac::ValueZeroOp>(op))
      return true;
    if (auto enumeration = dyn_cast<ac::EnumCreateOp>(op)) {
      if (!path.empty())
        return false;
      auto definition =
          ctx.analysis.resolveEnum(enumeration.getResult().getType(), op);
      if (failed(definition))
        return failure();
      return llvm::any_of(definition->members, [&](const auto &member) {
        return member.name == enumeration.getMemberAttr();
      });
    }
    if (auto toBits = dyn_cast<ac::EnumToBitsOp>(op)) {
      if (!path.empty())
        return false;
      add(toBits.getInput(), {});
      return true;
    }
    if (auto extract = dyn_cast<ac::BitsExtractOp>(op)) {
      if (!path.empty() ||
          !ctx.isClosedStatic(extract.getLow(), scope->bindings))
        return false;
      add(op->getOperand(0), {});
      return true;
    }
    if (isa<ac::BitsResizeOp>(op)) {
      if (!path.empty())
        return false;
      add(op->getOperand(0), {});
      return true;
    }
    if (auto create = dyn_cast<ac::StructCreateOp>(op)) {
      auto declaration =
          ctx.analysis.lookupStruct(create.getResult().getType());
      if (!declaration)
        return op->emitOpError() << "unresolved constant-plane struct";
      if (path.empty()) {
        for (Value input : create.getValues())
          add(input, {});
        return true;
      }
      for (auto [index, raw] : llvm::enumerate(declaration.getFields()))
        if (cast<DictionaryAttr>(raw).getAs<StringAttr>("name") ==
            path.front()) {
          add(create.getValues()[index], Path(path.begin() + 1, path.end()));
          return true;
        }
      return op->emitOpError() << "unknown constant-plane struct field";
    }
    if (auto get = dyn_cast<ac::StructGetOp>(op)) {
      Path requested{get.getFieldAttr()};
      llvm::append_range(requested, path);
      add(get.getValue(), std::move(requested));
      return true;
    }
    if (auto create = dyn_cast<ac::TableCreateOp>(op)) {
      for (Value input : create.getInputs())
        add(input, path);
      return true;
    }
    if (auto splat = dyn_cast<ac::TableSplatOp>(op)) {
      add(splat.getInput(), path);
      return true;
    }
    return false;
  }
  FailureOr<bool> constantPlaneEligible(Scope &s, Value value, Path path) {
    ConstantKey root = constantKey(s, value, path);
    if (auto found = constantMemo.find(root); found != constantMemo.end())
      return found->second == ConstantState::Constant;
    SmallVector<ConstantFrame, 8> stack;
    auto push = [&](ConstantKey key) -> LogicalResult {
      ConstantFrame frame{key, {}};
      auto admitted = constantDependencies(key, frame.dependencies);
      if (failed(admitted))
        return failure();
      frame.constant = *admitted;
      constantMemo[key] = ConstantState::Visiting;
      stack.push_back(std::move(frame));
      return success();
    };
    if (failed(push(root)))
      return failure();
    while (!stack.empty()) {
      auto &frame = stack.back();
      if (!frame.constant || frame.next == frame.dependencies.size()) {
        constantMemo[frame.key] =
            frame.constant ? ConstantState::Constant : ConstantState::Dynamic;
        stack.pop_back();
        continue;
      }
      ConstantKey dependency = frame.dependencies[frame.next];
      auto found = constantMemo.find(dependency);
      if (found == constantMemo.end()) {
        if (failed(push(dependency)))
          return failure();
        continue;
      }
      // Cycles and excluded dependencies retain the ordinary emitter's
      // diagnostics; they never receive static storage through this proof.
      frame.constant = found->second == ConstantState::Constant;
      ++frame.next;
    }
    return constantMemo.lookup(root) == ConstantState::Constant;
  }
  FailureOr<std::string> constantPlane(Scope &s, Value value, Path path) {
    auto exactType = planeType(value.getType(), s, path, value.getDefiningOp());
    if (failed(exactType))
      return failure();
    std::string initializerText;
    llvm::raw_string_ostream initializerStream(initializerText);
    WorkEmitter initializer(ctx, s.definition, initializerStream);
    initializer.promoteConstantPlanes = false;
    initializer.scopes.front() = s;
    auto constructed =
        initializer.emit(initializer.scopes.front(), value, path);
    if (failed(constructed))
      return failure();
    initializerStream.flush();
    auto result = name();
    // Only the completed static name enters the outer memo through emit().
    // Initializer temporaries belong solely to this capture-free lambda.
    std::string declaration;
    llvm::raw_string_ostream init(declaration);
    raw_ostream &dest = outline ? init : out;
    dest << "    static const " << *exactType << " " << result << " = [] {\n"
         << initializerText << "      return " << *constructed
         << ";\n    }();\n";
    if (outline) {
      auto borrowed = outline->plane(*exactType, result, true);
      dest << "    " << borrowed.storage << " = &" << result << ";\n";
      outline->initialize(init.str());
      result = borrowed.value;
    }
    constantScalars.insert(result);
    return result;
  }
  FailureOr<std::string> declarePlane(Scope &s, Value v, Path path = {}) {
    auto p = planeType(v.getType(), s, path,
                       v.getDefiningOp() ? v.getDefiningOp() : s.definition);
    if (failed(p))
      return failure();
    return planeDeclaration(*p, name());
  }
  void recordReuse(StringRef plane) {
    auto found = scalarProducers.find(plane);
    if (found != scalarProducers.end())
      sharedScalars->insert(found->second);
  }
  std::string broadcastPlane(StringRef source, StringRef outputLanes,
                             StringRef inputLanes) {
    recordReuse(source); // Broadcast lanes may read the same element repeatedly.
    auto view = "pyc_work_broadcast<(" + outputLanes.str() + "), (" +
                inputLanes.str() + ")>(" + source.str() + ")";
    if (constantScalars.contains(source))
      constantScalars.insert(view);
    return view;
  }
  FailureOr<std::string> scalarPlane(Scope &s, Value v, Path path) {
    Operation *op = v.getDefiningOp();
    auto resultPlan = fieldPlane(v.getType(), path, s, op);
    auto count = planeCount(v.getType(), s, op, path);
    if (failed(resultPlan) || failed(count))
      return failure();
    struct ScalarInput {
      Value value;
      Path path;
      std::string plane, packed;
      Type element;
      bool sameCount;
    };
    SmallVector<ScalarInput> inputs;
    auto gather = [&](Value input, Path p) -> FailureOr<std::string> {
      for (const auto &entry : inputs)
        if (entry.value == input && entry.path == p) {
          recordReuse(entry.plane);
          return entry.packed;
        }
      auto inputPlan = fieldPlane(input.getType(), p, s, op);
      if (failed(inputPlan))
        return failure();
      auto text = emit(s, input, p);
      if (failed(text))
        return failure();
      bool sameCount = resultPlan->count == inputPlan->count;
      if (!sameCount || isa<ac::EnumFromBitsOp>(op))
        recordReuse(*text);
      auto lane = sameCount ? std::string("pyc_lane")
                            : "((pyc_lane / (" + resultPlan->count + ")) * (" +
                                  inputPlan->count + ") + pyc_lane % (" +
                                  inputPlan->count + "))";
      auto packed = *text + ".element(" + lane + ").packed()";
      inputs.push_back({input, std::move(p), std::move(*text), packed,
                        inputPlan->element, sameCount});
      return packed;
    };
    auto expr = scalarExpression(s, v, path, gather);
    if (failed(expr))
      return failure();
    auto p = payload(resultPlan->element, s, op);
    if (failed(p))
      return failure();
    for (const auto &input : inputs) {
      if (!input.sameCount || *expr != input.packed)
        continue;
      auto inputPayload = payload(input.element, s, op);
      if (failed(inputPayload))
        return failure();
      if (*inputPayload == *p)
        return input.plane;
    }
    auto type = wireType("gfsim::table<" + *p + ", " + *count + ">");
    // Use the resolved plane references and lane layout. Distinct IR values
    // can denote the same calculation after field forwarding.
    auto [entry, inserted] = scalarPlanes.try_emplace(type + "\n" + *expr);
    if (!inserted) {
      recordReuse(entry->second);
      return entry->second;
    }
    // scalarExpression admits only pure computations. Literal roots and
    // already-proved inputs cannot observe any port, storage or per-Step state.
    bool constant = promoteConstantPlanes && !resetting &&
                    llvm::all_of(inputs, [&](const auto &in) {
                      return constantScalars.contains(in.plane);
                    });
    bool selectPlanes =
        isa<ac::BitsSelectOp>(op) && inputs.size() == 3 &&
        llvm::all_of(inputs, [](const auto &input) { return input.sameCount; });
    // Keep small, single-use calculations inside the consumer's lane loop.
    // All independent reads have already been scheduled by gather().
    if (outline && !constant && !sharedScalars->contains(v) && v.hasOneUse() &&
        expr->size() <= 1024) {
      if (selectPlanes)
        *expr = "pyc_work_select_lane(" + inputs[0].plane + ", " +
                inputs[1].plane + ", " + inputs[2].plane + ", pyc_lane).packed()";
      entry->second = "pyc_work_expression_view{[&](std::size_t pyc_lane) "
                      "noexcept { return " +
                      wireType(*p) + "::fromPacked(" + *expr + "); }}";
      return entry->second;
    }
    bool localConstant = constant && !outline;
    auto result = localConstant ? "pyc_scalar_" + std::to_string(nextName++)
                                : planeDeclaration(type, name());
    std::string initialization;
    llvm::raw_string_ostream init(initialization);
    raw_ostream &dest = constant && outline ? init : out;
    if (localConstant)
      dest << "    static const " << type << " " << result << " = [] {\n"
           << "      " << type << " plane;\n";
    StringRef destination = localConstant ? StringRef("plane") : StringRef(result);
    if (selectPlanes)
      dest << "    pyc_work_select(" << destination << ", " << inputs[0].plane << ", "
          << inputs[1].plane << ", " << inputs[2].plane << ");\n";
    else
      dest << "    for (std::size_t pyc_lane = 0; pyc_lane < " << *count
          << "; ++pyc_lane) " << destination
          << ".element(pyc_lane) = " << wireType(*p) << "::fromPacked(" << *expr
          << ");\n";
    if (localConstant)
      dest << "      return plane;\n    }();\n";
    if (constant) {
      constantScalars.insert(result);
      if (outline)
        outline->initialize(init.str());
    }
    if (sharedScalars && !outline)
      scalarProducers.try_emplace(result, v);
    entry->second = result;
    return result;
  }
  FailureOr<std::string> build(Scope &s, Value v, Path path) {
    if (auto arg = dyn_cast<BlockArgument>(v)) {
      if (s.regionMap && arg.getOwner() == &s.regionMap.getBody().front()) {
        auto map = s.regionMap;
        auto n = ctx.shapeSize(map.getShape(), map, false, s.bindings);
        if (failed(n))
          return failure();
        if (!arg.getArgNumber()) {
          auto result = declarePlane(s, v, path);
          auto p = payload(arg.getType(), s, map);
          if (failed(result) || failed(p))
            return failure();
          out << "    for (std::size_t pyc_lane = 0; pyc_lane < " << s.count
              << "; ++pyc_lane) " << *result
              << ".element(pyc_lane) = " << wireType(*p) << "::known(" << *p
              << "{pyc_lane % (" << *n << ")});\n";
          return *result;
        }
        unsigned operand = arg.getArgNumber() - 1;
        auto source = emit(*s.regionParent, map->getOperand(operand), path);
        if (failed(source))
          return failure();
        if (operand < map.getTables().size())
          return *source;
        auto plan = fieldPlane(v.getType(), path, s, map);
        if (failed(plan))
          return failure();
        return broadcastPlane(*source, "(" + *n + ") * (" + plan->count + ")",
                              plan->count);
      }
      if (auto rule = dyn_cast<ac::RuleOp>(arg.getOwner()->getParentOp()))
        return emit(s, rule.getCaptures()[arg.getArgNumber()], path);
      unsigned port = arg.getArgNumber();
      if (s.parent) {
        // This occurrence is evaluated in the parent's field schedule. Work
        // items that actually run separately receive their pins in run().
        return emit(*s.parent, s.occurrence->getOperand(port), path);
      }
      auto pin =
          id(cast<StringAttr>(s.definition.getInputNames()[port]).getValue(),
             s.definition);
      if (failed(pin))
        return failure();
      return projectPlane(s, v, path, s.object + *pin);
    }
    auto *op = v.getDefiningOp();
    if (!op)
      return failure();
    if (auto source = dyn_cast<ac::ClockSourceOp>(op))
      return emit(s, source.getInput(), path);
    if (auto rule = dyn_cast<ac::RuleOp>(op))
      return emit(s,
                  cast<ac::YieldOp>(rule.getBody().front().back())
                      .getValues()[cast<OpResult>(v).getResultNumber()],
                  path);
    if (auto queue = dyn_cast<ac::InstanceOp>(op);
        queue && ac::isQueueInstance(queue)) {
      unsigned port = cast<OpResult>(v).getResultNumber();
      for (auto &leaf : storage) {
        if (leaf.scope != &s || leaf.op != op)
          continue;
        if (!leaf.queueRead[port]) {
          auto config = ac::getQueueConfiguration(queue);
          if (failed(config))
            return failure();
          if (port == 0 &&
              config->getAs<StringAttr>("ready_policy").getValue() == "downstream_pop") {
            auto ready = emit(s, queue->getOperand(4));
            if (failed(ready) || failed(setPort(s, op, 4, {}, *ready)))
              return failure();
          }
          out << "    for (std::size_t pyc_lane = 0; pyc_lane < " << leaf.count
              << "; ++pyc_lane) " << leaf.prefix;
          if (port == 2)
            out << "output_tokens[pyc_lane] = " << leaf.kernel << "::readData(";
          else
            out << queuePinNames(true)[port]
                << ".element(pyc_lane) = " << leaf.kernel
                << (port == 0 || port == 3 ? "::readReady(" : "::readValid(");
          out << leaf.prefix << "state->current(pyc_lane)";
          if (port == 0)
            out << ", " << leaf.prefix << "out_ready.element(pyc_lane)";
          else if (port == 3)
            out << ", gfsim::wire<gfsim::Bits<1>>::fromPacked("
                   "gfsim::FourState<1>::known(gfsim::Bits<1>{0}))";
          out << ");\n";
          if (port == 2 && failed(queueTokenCopy(leaf, false)))
            return failure();
          leaf.queueRead[port] = true;
        }
        auto pin = pinObject(s, op, port, true);
        if (failed(pin))
          return failure();
        return projectPlane(s, v, path, *pin);
      }
      return queue.emitOpError() << "missing queue storage scope";
    }
    if (isa<ac::InstanceOp, ac::CollectionOp>(op)) {
      auto b = bind(op, s);
      if (failed(b))
        return failure();
      unsigned port = cast<OpResult>(v).getResultNumber();
      if (ctx.analysis.getPrimitiveKind(b->owner).empty()) {
        if (tasksFinished && &s == &scopes.front() &&
            llvm::is_contained(delegated, op)) {
          auto pin = pinObject(s, op, port, true);
          if (failed(pin))
            return failure();
          return projectPlane(s, v, path, *pin);
        }
        auto *nested = childScope(s, op);
        if (!nested)
          return op->emitOpError() << "missing hardware occurrence scope";
        auto yield =
            cast<ac::YieldOp>(nested->definition.getBody().front().back());
        return emit(*nested, yield.getValues()[port], path);
      }
      if (ctx.analysis.getPrimitiveKind(b->owner) == "byte_mem")
        for (auto &leaf : storage)
          if (leaf.scope == &s && leaf.op == op) {
            // Read only committed storage while evaluating combinational SSA.
            // The existing sampling loop still invokes Work once, after all
            // write pins are ready, to validate and stage the pending update.
            if (!leaf.readComputed) {
              auto address = emit(s, op->getOperand(2));
              if (failed(address) || failed(setPort(s, op, 2, {}, *address)))
                return failure();
              auto pins = kernelOutputs(leaf, "pyc_lane");
              if (failed(pins))
                return failure();
              out << "    for (std::size_t pyc_lane = 0; pyc_lane < "
                  << leaf.count << "; ++pyc_lane) " << leaf.kernel << "::read("
                  << leaf.prefix << "state->current(pyc_lane), " << leaf.prefix
                  << "raddr.element(pyc_lane), " << *pins << ");\n";
              leaf.readComputed = true;
            }
          }
      auto pin = pinObject(s, op, port, true);
      if (failed(pin))
        return failure();
      return projectPlane(s, v, path, *pin);
    }
    if (auto create = dyn_cast<ac::StructCreateOp>(op);
        create && !path.empty()) {
      for (auto [i, raw] : llvm::enumerate(
               ctx.analysis.lookupStruct(create.getResult().getType())
                   .getFields()))
        if (cast<DictionaryAttr>(raw).getAs<StringAttr>("name") == path.front())
          return emit(s, create.getValues()[i],
                      Path(path.begin() + 1, path.end()));
    }
    if (auto get = dyn_cast<ac::StructGetOp>(op)) {
      Path p{get.getFieldAttr()};
      llvm::append_range(p, path);
      return emit(s, get.getValue(), p);
    }
    if (isa<ac::TableCreateOp, ac::TableSplatOp, ac::TableViewOp,
            ac::TableMapOp, ac::TableIndexOp, ac::TableReadOp, ac::TableGetOp, ac::TableMatchOp,
            ac::TableChooseOp, ac::TableFoldOp>(op))
      return tableOperation(s, v, path);
    return scalarPlane(s, v, path);
  }
  struct RegionInput {
    unsigned argument;
    Path path;
    std::string plane;
  };
  FailureOr<SmallVector<RegionInput>> regionInputs(Scope &s, Region &r,
                                                   Value yield, Path path,
                                                   ValueRange operands,
                                                   bool ordinal) {
    SmallVector<RegionInput> inputs;
    SmallVector<std::pair<Value, Path>> seen;
    std::function<LogicalResult(Value, Path)> visit;
    visit = [&](Value v, Path p) -> LogicalResult {
      auto key = std::make_pair(v, p);
      if (llvm::is_contained(seen, key))
        return success();
      seen.push_back(key);
      if (auto arg = dyn_cast<BlockArgument>(v)) {
        unsigned i = arg.getArgNumber();
        if (ordinal && !i)
          return success();
        unsigned operand = ordinal ? i - 1 : i;
        auto text = emit(s, operands[operand], p);
        if (failed(text))
          return failure();
        inputs.push_back({i, p, *text});
        return success();
      }
      auto deps = ctx.analysis.getDependencies(v, p, s.bindings);
      if (failed(deps))
        return failure();
      for (auto d : *deps)
        if (failed(visit(d.value, d.path)))
          return failure();
      return success();
    };
    if (failed(visit(yield, path)))
      return failure();
    return inputs;
  }
  FailureOr<std::string> tableOperation(Scope &s, Value v, Path path) {
    auto *op = v.getDefiningOp();
    if (auto map = dyn_cast<ac::TableMapOp>(op)) {
      auto n = ctx.shapeSize(map.getShape(), op, false, s.bindings);
      if (failed(n))
        return failure();
      // The leading Table extent is the region's lane multiplier, so its
      // yielded plane already has the lane order of the result.
      regionScopes.push_back({s.definition, s.bindings, nullptr, nullptr,
                              s.object, "(" + s.count + " * (" + *n + "))",
                              &s, map});
      auto yielded = cast<ac::YieldOp>(map.getBody().front().back())
                         .getValues()[cast<OpResult>(v).getResultNumber()];
      return emit(regionScopes.back(), yielded, path);
    }
    if (auto splat = dyn_cast<ac::TableSplatOp>(op)) {
      auto source = emit(s, splat.getInput(), path);
      auto inputPlan = fieldPlane(splat.getInput().getType(), path, s, op);
      auto resultPlan = fieldPlane(v.getType(), path, s, op);
      if (failed(source) || failed(inputPlan) || failed(resultPlan))
        return failure();
      return broadcastPlane(*source, resultPlan->count, inputPlan->count);
    }
    if (known && !isa<ac::TableCreateOp, ac::TableViewOp, ac::TableReadOp,
                      ac::TableGetOp>(op))
      return failure();
    if (promoteConstantPlanes && !known && !resetting && !s.regionParent &&
        isa<ac::TableCreateOp>(op)) {
      auto selected = fieldType(v.getType(), path, s, op);
      if (failed(selected))
        return failure();
      if (isa<ac::BitsType, ac::EnumType>(*selected)) {
        auto eligible = constantPlaneEligible(s, v, path);
        if (failed(eligible))
          return failure();
        if (*eligible)
          return constantPlane(s, v, path);
      }
    }
    auto result = declarePlane(s, v, path);
    if (failed(result))
      return failure();
    auto e = fieldType(v.getType(), path, s, op);
    auto p = failed(e) ? FailureOr<std::string>(failure()) : payload(*e, s, op);
    if (failed(p))
      return failure();
    auto resultCount = planeCount(v.getType(), s, op, path);
    if (failed(resultCount))
      return failure();
    auto resultPlan = fieldPlane(v.getType(), path, s, op);
    if (failed(resultPlan))
      return failure();
    if (auto create = dyn_cast<ac::TableCreateOp>(op)) {
      for (auto [i, input] : llvm::enumerate(create.getInputs())) {
        auto text = emit(s, input, path);
        auto inputPlan = fieldPlane(input.getType(), path, s, op);
        if (failed(text) || failed(inputPlan))
          return failure();
        out << "    for (std::size_t pyc_lane = 0; pyc_lane < " << s.count
            << "; ++pyc_lane) for (std::size_t pyc_field = 0; pyc_field < ("
            << inputPlan->count << "); ++pyc_field) " << *result
            << ".element((pyc_lane * " << create.getInputs().size() << " + "
            << i << ") * (" << inputPlan->count << ") + pyc_field) = "
            << *text << ".element(pyc_lane * (" << inputPlan->count
            << ") + pyc_field);\n";
      }
      return *result;
    }
    if (auto view = dyn_cast<ac::TableViewOp>(op)) {
      auto input = emit(s, view.getInput(), path);
      auto in = fieldPlane(view.getInput().getType(), path, s, op);
      auto n = cardinality(v.getType(), s, op);
      if (failed(input) || failed(in) || failed(n))
        return failure();
      auto suffix = "(" + resultPlan->count + ") / (" + *n + ")";
      auto index = ctx.viewIndex(
          view, "((pyc_lane / (" + suffix + ")) % (" + *n + "))",
          false, s.bindings);
      if (failed(index))
        return failure();
      out << "    for (std::size_t pyc_lane = 0; pyc_lane < " << *resultCount
          << "; ++pyc_lane) " << *result << ".element(pyc_lane) = " << *input
          << ".element((pyc_lane / (" << resultPlan->count << ")) * ("
          << in->count << ") + (" << *index << ") * ("
          << suffix << ") + pyc_lane % (" << suffix << "));\n";
      return *result;
    }
    if (auto match = dyn_cast<ac::TableMatchOp>(op)) {
      auto yielded =
          cast<ac::YieldOp>(match.getBody().front().back()).getValues()[0];
      auto inputs = regionInputs(s, match.getBody(), yielded, {},
                                 match.getOperands(), false);
      auto n = cardinality(match.getInput().getType(), s, op);
      if (failed(inputs) || failed(n))
        return failure();
      out << "    for (std::size_t pyc_lane = 0; pyc_lane < " << s.count
          << "; ++pyc_lane) {\n      " << *result
          << ".element(pyc_lane) = gfsim::wire<" << *p << ">::known(" << *p
          << "{0});\n      for (std::size_t pyc_element = 0; pyc_element < "
          << *n << "; ++pyc_element) {\n";
      auto expr = regionExpression(
          s, match.getBody(), yielded, {},
          [&](BlockArgument a, Path q) -> FailureOr<std::string> {
            for (auto &input : *inputs)
              if (input.argument == a.getArgNumber() && input.path == q)
                return input.plane + ".element(" +
                       (a.getArgNumber()
                            ? "pyc_lane"
                            : "(pyc_lane * (" + *n + ") + pyc_element)") +
                       ").packed()";
            return failure();
          });
      if (failed(expr))
        return failure();
      out << "        " << *result
          << ".element(pyc_lane).assignSlice(pyc_element, " << *expr
          << ");\n      }\n    }\n";
      return *result;
    }
    if (isa<ac::TableReadOp, ac::TableGetOp>(op)) {
      Value tableInput = op->getOperand(0), indexValue = op->getOperand(1);
      auto index = emit(s, indexValue);
      auto n = cardinality(cast<ac::TableType>(tableInput.getType()), s, op);
      auto iw = width(indexValue.getType(), s, op);
      if (failed(index) || failed(n) || failed(iw))
        return failure();
      if (known) {
        // An out-of-range lookup yields X. Admit this plan only when the
        // closed extent covers every value representable by the index.
        knownConditions.insert(knownApi.str() + "coversIndex<" + *iw + ">(" +
                               *n + ")");
        if (isa<ac::TableGetOp>(op) && cast<OpResult>(v).getResultNumber()) {
          out << "    for (std::size_t pyc_lane = 0; pyc_lane < " << s.count
              << "; ++pyc_lane) " << *result
              << ".element(pyc_lane) = " << wireType(*p) << "::known(" << *p
              << "{1});\n";
          return *result;
        }
        auto input = emit(s, tableInput, path);
        if (failed(input))
          return failure();
        out << "    for (std::size_t pyc_lane = 0; pyc_lane < " << s.count
            << "; ++pyc_lane) for (std::size_t pyc_field = 0; pyc_field < ("
            << resultPlan->count << "); ++pyc_field) " << *result
            << ".element(pyc_lane * (" << resultPlan->count
            << ") + pyc_field) = " << *input << ".element((pyc_lane * (" << *n
            << ") + " << *index
            << ".element(pyc_lane).packed().value().value()) * ("
            << resultPlan->count << ") + pyc_field);\n";
        return *result;
      }
      std::string compareWidth =
          "std::max<unsigned>(" + *iw +
          ", std::bit_width(static_cast<std::uint64_t>(" + *n + ")))";
      auto range =
          "gfsim::compare<gfsim::ComparePredicate::ULT>(gfsim::zero_extend<" +
          compareWidth + ">(" + *index +
          ".element(pyc_lane).packed()), gfsim::FourState<" + compareWidth +
          ">::known(gfsim::Bits<" + compareWidth + ">{" + *n + "}))";
      if (isa<ac::TableGetOp>(op) && cast<OpResult>(v).getResultNumber()) {
        out << "    for (std::size_t pyc_lane = 0; pyc_lane < " << s.count
            << "; ++pyc_lane) " << *result
            << ".element(pyc_lane) = gfsim::wire<" << *p << ">::fromPacked("
            << range << ");\n";
        return *result;
      }
      auto input = emit(s, tableInput, path);
      if (failed(input))
        return failure();
      out << "    for (std::size_t pyc_lane = 0; pyc_lane < " << s.count
          << "; ++pyc_lane) {\n      auto pyc_range = " << range
          << ";\n      for (std::size_t pyc_field = 0; pyc_field < ("
          << resultPlan->count << "); ++pyc_field) {\n        " << *result
          << ".element(pyc_lane * (" << resultPlan->count
          << ") + pyc_field) = gfsim::wire<" << *p
          << ">::unknown();\n        if (pyc_range.isFullyKnown() && "
             "pyc_range.value().toBool()) "
          << *result << ".element(pyc_lane * (" << resultPlan->count
          << ") + pyc_field) = " << *input
          << ".element((pyc_lane * (" << *n << ") + " << *index
          << ".element(pyc_lane).packed().value().value()) * ("
          << resultPlan->count << ") + pyc_field);\n      }\n    }\n";
      return *result;
    }
    if (auto index = dyn_cast<ac::TableIndexOp>(op)) {
      auto n = ctx.shapeSize(index.getShape(), op, false, s.bindings);
      auto w = width(v.getType(), s, op);
      if (failed(n) || failed(w))
        return failure();
      SmallVector<std::string> coords, widths, extents;
      for (auto c : index.getCoords()) {
        auto text = emit(s, c);
        auto bits = width(c.getType(), s, op);
        if (failed(text) || failed(bits))
          return failure();
        coords.push_back(*text);
        widths.push_back(*bits);
      }
      for (auto raw : index.getShape()) {
        auto text =
            ctx.staticValue(cast<ac::StaticExprAttr>(raw), s.bindings, op);
        if (failed(text))
          return failure();
        extents.push_back(*text);
      }
      std::string sumWidth = "(std::max<unsigned>({" + join(widths, ", ") +
                             "}) + std::bit_width(static_cast<std::uint64_t>(" +
                             *n +
                             ")) + std::bit_width(static_cast<std::uint64_t>(" +
                             std::to_string(widths.size()) + ")))";
      out << "    for (std::size_t pyc_lane = 0; pyc_lane < " << s.count
          << "; ++pyc_lane) {\n      auto pyc_bounds = "
             "gfsim::FourState<1>::known(gfsim::Bits<1>{1});\n      auto "
             "pyc_sum = gfsim::FourState<"
          << sumWidth << ">::known(gfsim::Bits<" << sumWidth << ">{0});\n";
      for (unsigned i = 0; i < coords.size(); ++i) {
        std::string cw = "std::max<unsigned>(" + widths[i] +
                         ", std::bit_width(static_cast<std::uint64_t>(" +
                         extents[i] + ")))";
        std::string stride = "1";
        for (unsigned j = i + 1; j < extents.size(); ++j)
          stride += " * (" + extents[j] + ")";
        out << "      pyc_bounds = gfsim::bit_and(pyc_bounds, "
               "gfsim::compare<gfsim::ComparePredicate::ULT>(gfsim::zero_"
               "extend<"
            << cw << ">(" << coords[i]
            << ".element(pyc_lane).packed()), gfsim::FourState<" << cw
            << ">::known(gfsim::Bits<" << cw << ">{" << extents[i]
            << "})));\n      pyc_sum = gfsim::add(pyc_sum, "
               "gfsim::mul(gfsim::zero_extend<"
            << sumWidth << ">(" << coords[i]
            << ".element(pyc_lane).packed()), gfsim::FourState<" << sumWidth
            << ">::known(gfsim::Bits<" << sumWidth << ">{" << stride
            << "})));\n";
      }
      out << "      " << *result << ".element(pyc_lane) = gfsim::wire<" << *p
          << ">::fromPacked(gfsim::select(pyc_bounds, gfsim::truncate<" << *w
          << ">(pyc_sum), gfsim::FourState<" << *w << ">::known(gfsim::Bits<"
          << *w << ">{" << *n << "})));\n    }\n";
      return *result;
    }
    if (auto choose = dyn_cast<ac::TableChooseOp>(op)) {
      auto mask = emit(s, choose.getMask());
      auto n = cardinality(choose.getInput().getType(), s, op);
      auto iw = width(choose.getResult(0).getType(), s, op);
      auto mw = width(choose.getMask().getType(), s, op);
      if (failed(mask) || failed(n) || failed(iw) || failed(mw))
        return failure();
      SmallVector<std::string> results;
      for (Value output : choose.getResults()) {
        if (output == v)
          results.push_back(*result);
        else {
          auto text = declarePlane(s, output);
          if (failed(text))
            return failure();
          results.push_back(*text);
        }
        memoize(s, output, {}, results.back());
      }
      auto c = choose.getCount();
      out << "    for (std::size_t pyc_lane = 0; pyc_lane < " << s.count
          << "; ++pyc_lane) {\n      auto pyc_remaining = " << *mask
          << ".element(pyc_lane).packed();\n      "
             "std::array<gfsim::wire<gfsim::Bits<"
          << *iw << ">>, " << c
          << "> pyc_indices;\n      std::array<gfsim::wire<gfsim::Bits<1>>, "
          << c
          << "> pyc_valids;\n      for (std::size_t pyc_rank = 0; pyc_rank < "
          << c << "; ++pyc_rank) {\n        auto pyc_index = gfsim::FourState<"
          << *iw << ">::known(gfsim::Bits<" << *iw
          << ">{0});\n        auto pyc_valid = "
             "gfsim::FourState<1>::known(gfsim::Bits<1>{0});\n";
      if (choose.getOrder() == "low")
        out << "        for (std::size_t pyc_bit = " << *n
            << "; pyc_bit-- > 0;) {\n";
      else
        out << "        for (std::size_t pyc_bit = 0; pyc_bit < " << *n
            << "; ++pyc_bit) {\n";
      out << "          auto pyc_hit = gfsim::extract<1>(pyc_remaining, "
             "pyc_bit);\n          pyc_valid = gfsim::bit_or(pyc_valid, "
             "pyc_hit);\n          pyc_index = gfsim::select(pyc_hit, "
             "gfsim::FourState<"
          << *iw << ">::known(gfsim::Bits<" << *iw
          << ">{pyc_bit}), pyc_index);\n        }\n        "
             "pyc_indices[pyc_rank] = gfsim::wire<gfsim::Bits<"
          << *iw
          << ">>::fromPacked(pyc_index); pyc_valids[pyc_rank] = "
             "gfsim::wire<gfsim::Bits<1>>::fromPacked(pyc_valid);\n        for "
             "(std::size_t pyc_bit = 0; pyc_bit < "
          << *n
          << "; ++pyc_bit) {\n          auto pyc_remove = "
             "gfsim::bit_and(pyc_valid, "
             "gfsim::compare<gfsim::ComparePredicate::EQ>(pyc_index, "
             "gfsim::FourState<"
          << *iw << ">::known(gfsim::Bits<" << *iw
          << ">{pyc_bit})));\n          pyc_remaining.assignSlice(pyc_bit, "
             "gfsim::bit_and(gfsim::extract<1>(pyc_remaining, pyc_bit), "
             "gfsim::bit_not(pyc_remove)));\n        }\n      }\n";
      for (unsigned i = 0; i < results.size(); ++i) {
        auto pt = payload(choose.getResult(i).getType(), s, op);
        if (failed(pt))
          return failure();
        out << "      " << results[i] << ".element(pyc_lane) = gfsim::wire<"
            << *pt << ">::fromPacked("
            << (i < uint64_t(c) ? "pyc_indices[" : "pyc_valids[")
            << (i % uint64_t(c)) << "].packed());\n";
      }
      out << "    }\n";
      return results[cast<OpResult>(v).getResultNumber()];
    }
    if (auto fold = dyn_cast<ac::TableFoldOp>(op)) {
      auto input = emit(s, fold.getInput());
      auto n = cardinality(fold.getInput().getType(), s, op);
      auto w = width(v.getType(), s, op);
      if (failed(input) || failed(n) || failed(w))
        return failure();
      std::string combine;
      if (fold.getKind() == "min" || fold.getKind() == "max")
        combine = "gfsim::select(gfsim::compare<gfsim::ComparePredicate::" +
                  std::string(fold.getKind() == "min" ? "ULE" : "UGE") +
                  ">(pyc_left, pyc_right), pyc_left, pyc_right)";
      else {
        auto kind = llvm::StringSwitch<StringRef>(fold.getKind())
                        .Case("and", "bit_and")
                        .Case("or", "bit_or")
                        .Case("xor", "bit_xor")
                        .Default(fold.getKind());
        combine = "gfsim::" + kind.str() + "(pyc_left, pyc_right)";
      }
      out << "    for (std::size_t pyc_lane = 0; pyc_lane < " << s.count
          << "; ++pyc_lane) {\n      std::array<gfsim::wire<gfsim::Bits<" << *w
          << ">>, " << *n
          << "> pyc_tree;\n      for (std::size_t pyc_element = 0; pyc_element "
             "< "
          << *n << "; ++pyc_element) pyc_tree[pyc_element] = " << *input
          << ".element(pyc_lane * (" << *n
          << ") + pyc_element);\n      for (std::size_t pyc_nodes = " << *n
          << "; pyc_nodes > 1; pyc_nodes = (pyc_nodes + 1) / 2) {\n        for "
             "(std::size_t pyc_pair = 0; pyc_pair < pyc_nodes / 2; ++pyc_pair) "
             "{\n          auto pyc_left = pyc_tree[2 * pyc_pair].packed(), "
             "pyc_right = "
             "pyc_tree[2 * pyc_pair + 1].packed();\n          "
             "pyc_tree[pyc_pair] = gfsim::wire<"
          << *p << ">::fromPacked(" << combine
          << ");\n        }\n        if (pyc_nodes % 2) pyc_tree[pyc_nodes / "
             "2] "
             "= pyc_tree[pyc_nodes - 1];\n      }\n      "
          << *result << ".element(pyc_lane) = gfsim::wire<" << *p
          << ">::fromPacked(pyc_tree[0].packed());\n    }\n";
      return *result;
    }
    return op->emitOpError() << "operation lacks table C++ emission";
  }
  LogicalResult outputs(Scope &s) {
    auto yield = cast<ac::YieldOp>(s.definition.getBody().front().back());
    for (auto [port, value] : llvm::enumerate(yield.getValues())) {
      auto text = emit(s, value);
      auto name =
          id(cast<StringAttr>(s.definition.getOutputNames()[port]).getValue(),
             s.definition);
      auto count = planeCount(value.getType(), s, s.definition);
      if (failed(text) || failed(name) || failed(count))
        return failure();
      out << "    for (std::size_t pyc_pin = 0; pyc_pin < " << *count
          << "; ++pyc_pin) " << s.object << *name
          << ".element(pyc_pin) = " << *text << ".element(pyc_pin);\n";
    }
    return success();
  }
  HardwareEmitContext &ctx;
  raw_ostream &out;
  bool resetting;
  CppWorkOutlining *outline = nullptr;
  bool probeSize = false, exceededSize = false;
  bool known;
  std::set<std::string> knownConditions;
  bool promoteConstantPlanes = true;
  llvm::DenseMap<ConstantKey, ConstantState> constantMemo;
  llvm::StringMap<std::string> scalarPlanes;
  llvm::DenseSet<Value> *sharedScalars = nullptr;
  llvm::StringMap<Value> scalarProducers;
  llvm::StringSet<> constantScalars;
  bool tasksFinished = false;
  SmallVector<Operation *> delegated;
  llvm::DenseMap<Operation *, uint64_t> costs;
  std::deque<Scope> scopes, regionScopes;
  SmallVector<Leaf> storage;
  SmallVector<Node> memo, active;
  unsigned nextName = 0;
};
struct ChildInfo {
  Operation *op;
  ac::HardwareBindings bindings;
  std::string name, count, type;
  bool leaf;
  // Position of this occurrence among the definition's `ac.instance` and
  // `ac.collection` children, which is the order the observation plan uses.
  unsigned observationIndex;
};
FailureOr<SmallVector<ChildInfo>> childInfo(HardwareEmitContext &ctx,
                                            ac::ModuleOp definition) {
  SmallVector<ChildInfo> result;
  unsigned observationIndex = 0;
  ac::HardwareBindings parent;
  parent.owner = definition;
  for (Operation &op : definition.getBody().front())
    if (isa<ac::InstanceOp, ac::CollectionOp>(op)) {
      bool observed = true;
      auto name = legalizeIdentifier(
          op.getAttrOfType<StringAttr>("instance_name").getValue(),
          [&] { return op.emitOpError(); });
      auto b = isa<ac::InstanceOp>(op)
              ? ctx.analysis.bindInstance(cast<ac::InstanceOp>(op), parent)
              : ctx.analysis.bindInstance(cast<ac::CollectionOp>(op), parent);
      if (failed(name) || failed(b))
        return failure();
      std::string count = "pyc_count";
      if (auto c = dyn_cast<ac::CollectionOp>(op)) {
        auto n = ctx.shapeSize(c.getShape(), &op, false, parent);
        if (failed(n))
          return failure();
        count = "(pyc_count * (" + *n + "))";
      }
      bool leaf = isQueue(&op) ||
                  !ctx.analysis.getPrimitiveKind(b->owner).empty();
      auto type = isQueue(&op)
                      ? queueKernelType(ctx, cast<ac::InstanceOp>(op), parent)
                  : leaf ? ctx.cppBoundModuleType(b->owner, *b, &op, true)
                         : ctx.cppBoundFamilyType(b->owner, *b, &op, count);
      if (failed(type))
        return failure();
      result.push_back({&op, *b, ownerPrefix(&op).str() + *name, count, *type,
                        leaf, observed ? observationIndex++ : 0});
    }
  return result;
}
} // namespace
LogicalResult emitHardwareCppDefinition(HardwareEmitContext &ctx,
                                        ac::ModuleOp definition,
                                        raw_ostream &out) {
  const auto &names = ctx.names(definition);
  auto layout = ac::getModulePortLayout(definition);
  auto rootBindings = ctx.rootBindings();
  if (failed(layout) || failed(rootBindings))
    return failure();
  const bool selectedRoot = rootBindings->owner == definition.getOperation();
  const auto *clockPlan = ctx.causalClocks();
  const bool causal =
      clockPlan && llvm::any_of(clockPlan->occurrences, [&](const auto &owner) {
        return owner.definition == definition;
      });
  const unsigned scalarInputCount =
      selectedRoot ? layout->sourceInputCount
                   : definition.getFunctionType().getNumInputs();
  SmallVector<unsigned> scalarOutputIndices;
  unsigned sourceOutputs = selectedRoot
                               ? layout->sourceOutputCount
                               : definition.getFunctionType().getNumResults();
  for (unsigned i = 0; i < sourceOutputs; ++i)
    scalarOutputIndices.push_back(i);
  if (selectedRoot)
    for (int64_t companion : layout->outputValidity)
      if (companion >= 0)
        scalarOutputIndices.push_back(companion);
  SmallVector<Type> scalarOutputTypes;
  SmallVector<Attribute> scalarOutputNames;
  for (unsigned index : scalarOutputIndices) {
    scalarOutputTypes.push_back(definition.getFunctionType().getResult(index));
    scalarOutputNames.push_back(definition.getOutputNames()[index]);
  }
  const bool bindRootInputs =
      selectedRoot && !layout->rootInputDefaults.empty();
  // Native observation plumbing is emitted only for a definition whose subtree
  // carries at least one `ac.observe` site, which keeps the generated code of
  // every unobserved design byte-identical.
  auto subtreeWidth = cppObservationSubtreeWidth(ctx, definition);
  if (failed(subtreeWidth))
    return failure();
  bool observes = *subtreeWidth != 0;
  if (causal && selectedRoot && observes)
    return definition.emitOpError()
           << "registered clock waves do not yet support observations";
  auto laneStride = cppObservationLaneStride(ctx, definition);
  if (failed(laneStride))
    return failure();
  auto id = [&](StringRef raw) {
    return legalizeIdentifier(raw, [&] { return definition.emitOpError(); });
  };
  SmallVector<std::string> formals, actuals;
  for (auto raw : definition.getParameters()) {
    auto name = ctx.cppFormalName(
        cast<DictionaryAttr>(raw).getAs<StringAttr>("name").getValue(),
        definition);
    if (failed(name))
      return failure();
    formals.push_back("std::int64_t " + *name);
    actuals.push_back(*name);
  }
  for (auto raw : definition.getTypeParameters()) {
    auto name = ctx.cppFormalName(cast<StringAttr>(raw).getValue(), definition);
    if (failed(name))
      return failure();
    formals.push_back("typename " + *name);
    actuals.push_back(*name);
  }
  auto children = childInfo(ctx, definition);
  if (failed(children))
    return failure();
  if (!names.cppNamespace.empty())
    out << "namespace " << names.cppNamespace << " {\n";
  out << "template <std::size_t pyc_count"
      << (formals.empty() ? "" : ", " + join(formals, ", ")) << ">\nclass "
      << names.cppFamilyClass << " final {\npublic:\n  explicit "
      << names.cppFamilyClass
      << "(std::string instanceName, "
         "gfsim::WorkExecutor *executor = nullptr";
  if (observes)
    out << ", pyc_observation_sink *pyc_sink = nullptr, "
           "std::size_t pyc_observation_base = 0";
  out << ") : "
         "pyc_work_executor_(executor)";
  if (observes)
    out << ", pyc_sink_(pyc_sink), pyc_observation_base_(pyc_observation_base)";
  for (auto &child : *children) {
    out << ", ";
    if (child.leaf)
      out << child.name << "_state(std::make_shared<gfsim::collection_storage<"
          << child.type << ">>(" << child.count << "))";
    else {
      auto observedChild = cppObservationSubtreeWidth(
          ctx, cast<ac::ModuleOp>(child.bindings.owner));
      if (failed(observedChild))
        return failure();
      out << child.name << "(std::make_shared<" << child.type
          << ">(instanceName + \"." << child.name << "\", executor";
      if (observes && *observedChild != 0) {
        auto units =
            cppObservationChildBase(ctx, definition, child.observationIndex);
        if (failed(units))
          return failure();
        out << ", pyc_sink, pyc_observation_base + pyc_count * (" << *units
            << ")";
      }
      out << "))";
    }
  }
  out << " {}\n  " << names.cppFamilyClass << "(const " << names.cppFamilyClass
      << " &) = delete;\n  " << names.cppFamilyClass << " &operator=(const "
      << names.cppFamilyClass << " &) = delete;\n";
  SmallVector<std::string> macroOutputs;
  auto familyPorts = [&](TypeRange types, ArrayAttr names, StringRef prefix,
                         StringRef count, const ac::HardwareBindings &bindings,
                         Operation *site) -> LogicalResult {
    for (auto [type, raw] : llvm::zip(types, names)) {
      auto p = ctx.cppType(type, bindings, site);
      auto n = id(cast<StringAttr>(raw).getValue());
      if (failed(p) || failed(n))
        return failure();
      out << "  gfsim::wire<gfsim::table<" << *p << ", " << count << ">> "
          << prefix << *n << ";\n";
    }
    return success();
  };
  ac::HardwareBindings parent;
  parent.owner = definition;
  if (failed(familyPorts(definition.getFunctionType().getInputs(),
                         definition.getInputNames(), "", "pyc_count", parent,
                         definition)) ||
      failed(familyPorts(definition.getFunctionType().getResults(),
                         definition.getOutputNames(), "", "pyc_count", parent,
                         definition)))
    return failure();
  for (auto &child : *children) {
    if (!child.leaf) {
      out << "  std::shared_ptr<" << child.type << "> " << child.name << ";\n";
      continue;
    }
    out << "  std::shared_ptr<gfsim::collection_storage<" << child.type << ">> "
        << child.name << "_state;\n";
    if (auto queue = dyn_cast<ac::InstanceOp>(child.op);
        queue && ac::isQueueInstance(queue)) {
      Builder builder(definition.getContext());
      auto inputNames = builder.getStrArrayAttr(queuePinNames(false));
      auto outputNames = builder.getStrArrayAttr(queuePinNames(true));
      if (failed(familyPorts(queue->getOperandTypes(), inputNames,
                             child.name + "_", child.count, parent,
                             queue)) ||
          failed(familyPorts(queue->getResultTypes(), outputNames,
                             child.name + "_", child.count, parent,
                             queue)))
        return failure();
      auto token = ctx.cppType(queue->getOperand(3).getType(), parent, queue);
      if (failed(token))
        return failure();
      for (StringRef direction : {"input", "output"})
        out << "  std::array<gfsim::wire<" << *token << ">, " << child.count
            << "> " << child.name << "_" << direction << "_tokens;\n";
      continue;
    }
    auto sig = cast<FunctionType>(
        child.bindings.owner->getAttrOfType<TypeAttr>("function_type")
            .getValue());
    if (failed(familyPorts(
            sig.getInputs(),
            child.bindings.owner->getAttrOfType<ArrayAttr>("input_names"),
            child.name + "_", child.count, child.bindings, child.op)) ||
        failed(familyPorts(
            sig.getResults(),
            child.bindings.owner->getAttrOfType<ArrayAttr>("output_names"),
            child.name + "_", child.count, child.bindings, child.op)))
      return failure();
  }
  if (causal) {
    for (auto raw : definition.getOutputNames()) {
      auto name = id(cast<StringAttr>(raw).getValue());
      if (failed(name))
        return failure();
      macroOutputs.push_back(*name);
    }
    for (auto &child : *children) {
      if (!child.leaf)
        continue;
      auto kind = ctx.analysis.getPrimitiveKind(child.bindings.owner);
      if (kind != "dff" && kind != "dffe")
        return child.op->emitOpError()
               << "registered clock waves require register-only storage";
      for (auto raw :
           child.bindings.owner->getAttrOfType<ArrayAttr>("output_names")) {
        auto name = id(cast<StringAttr>(raw).getValue());
        if (failed(name))
          return failure();
        macroOutputs.push_back(child.name + "_" + *name);
      }
    }
    out << "private:\n  bool pyc_macrostep_active_ = false;\n";
    for (const auto &name : macroOutputs)
      out << "  decltype(" << name << ") pyc_saved_" << name << ";\n";
    out << "public:\n";
  }
  emitCppCheckStorage(ctx, definition, out);
  out << "  void pyc_clear_check_snapshots() noexcept {\n";
  emitCppCheckClear(ctx, definition, out);
  for (auto &child : *children)
    if (!child.leaf)
      out << "    " << child.name << "->pyc_clear_check_snapshots();\n";
  out << "  }\n";
  out << "  void pyc_stage_sampling_reset() noexcept {\n";
  emitCppSamplingReset(ctx, definition, out);
  for (auto &child : *children)
    if (!child.leaf)
      out << "    " << child.name << "->pyc_stage_sampling_reset();\n";
  out << "  }\n";
  if (observes)
    out << "  // One staging entry per descriptor owned by this definition. A\n"
           "  // Gauge publishes the raw unsigned bit pattern; a one-bit "
           "Event\n"
           "  // keeps the source bool shape the runner protocol carries.\n"
           "  template <bool pyc_event_bool, unsigned pyc_width>\n"
           "  void pyc_stage_observation(std::size_t pyc_lane, "
           "std::size_t pyc_site, const gfsim::FourState<pyc_width> "
           "&pyc_value, bool pyc_valid, "
           "bool pyc_path) noexcept {\n"
           "    if (pyc_sink_ == nullptr || pyc_sink_->slots == nullptr || "
           "pyc_sink_->system == nullptr) return;\n"
           "    pyc_sink_->slots->StagePacked(pyc_observation_base_ + pyc_lane "
           "* "
        << *laneStride
        << " + pyc_site, pyc_value, pyc_event_bool, pyc_valid, pyc_path, "
           "pyc_sink_->system->cycle());\n"
           "  }\n";
  // Children that Work already delegates own all of their state, so their
  // Xfer commits are independent and can share the same pool. Only built when
  // a parallel depth is set, with the same level gate Work uses; otherwise
  // the emitted Xfer is unchanged.
  SmallVector<Operation *> xferDelegated;
  if (const unsigned xferDepth = HardwareEmitContext::parallelDepth();
      xferDepth > 0 && ctx.parallelLevel(definition) < xferDepth) {
    auto partitions = ctx.analysis.getIndependentWorkSubtrees(definition);
    if (failed(partitions))
      return failure();
    xferDelegated = std::move(*partitions);
  }
  std::string workBody;
  llvm::raw_string_ostream workStream(workBody);
  WorkEmitter work(ctx, definition, workStream, false, nullptr, true);
  auto emitted = work.run();
  if (failed(emitted) && !work.needsOutlining())
    return failure();
  if (work.needsOutlining() ||
      workBody.size() > CppWorkOutlining::outlineTriggerBytes) {
    CppWorkOutlining outline;
    if (failed(WorkEmitter::emitOutlined(ctx, definition, outline)))
      return failure();
    std::string guard;
    if (!observes && !causal) {
      CppWorkOutlining knownOutline;
      auto known = WorkEmitter::emitOutlined(ctx, definition, knownOutline, true);
      if (succeeded(known)) {
        guard = *known;
        if (guard.empty())
          guard = "true";
        knownOutline.emit(out, true);
      }
    }
    outline.emit(out, false, guard);
  } else {
    out << "  void Work() {\n    pyc_clear_check_snapshots();\n    try {\n"
        << workBody << "    } catch (...) { DiscardNext(); throw; }\n  }\n";
  }
  if (causal) {
    out << "  template <class Seed> void pyc_begin_macrostep(Seed &seed) {\n"
           "    if (pyc_macrostep_active_) throw "
           "std::logic_error(\"macrostep already active\");\n";
    for (const auto &name : macroOutputs)
      out << "    pyc_saved_" << name << " = " << name << ";\n";
    for (const auto &binding : ctx.sourceChecks().samplingBindings)
      if (binding.definition == definition)
        out << "    pyc_sampling_wave_clock_" << binding.localOrdinal
            << " = pyc_sampling_clock_" << binding.localOrdinal << ";\n";
    out << "    pyc_macrostep_active_ = true;\n    try {\n";
    for (auto &child : *children)
      if (child.leaf)
        out << "      " << child.name
            << "_state->begin_macrostep([&](std::size_t lane, auto &current) { "
               "seed(static_cast<const void *>("
            << child.name << "_state.get()), lane, current.clock); });\n";
      else
        out << "      " << child.name << "->pyc_begin_macrostep(seed);\n";
    out << "    } catch (...) { DiscardNext(); throw; }\n  }\n"
           "  void pyc_work_wave() { Work(); }\n"
           "  void pyc_settle_wave() {\n";
    WorkEmitter settle(ctx, definition, out);
    if (failed(settle.settle()))
      return failure();
    out << "  }\n  bool pyc_advance_wave() noexcept {\n"
           "    if (!pyc_macrostep_active_) return false;\n"
           "    bool accepted = true;\n";
    for (auto &child : *children) {
      if (!child.leaf) {
        out << "    accepted &= " << child.name << "->pyc_advance_wave();\n";
        continue;
      }
      SmallVector<std::string> q;
      for (auto raw :
           child.bindings.owner->getAttrOfType<ArrayAttr>("output_names")) {
        auto name = id(cast<StringAttr>(raw).getValue());
        if (failed(name))
          return failure();
        q.push_back(child.name + "_" + *name + ".element(pyc_lane)");
      }
      out << "    accepted &= " << child.name
          << "_state->advance_wave([&](std::size_t pyc_lane) noexcept { return typename "
          << child.type << "::Outputs{" << join(q, ", ") << "}; });\n";
    }
    out << "    if (!accepted) return false;\n";
    emitCppSamplingXfer(ctx, definition, out);
    out << "    return true;\n  }\n"
           "  bool pyc_macrostep_ready() const noexcept {\n"
           "    if (!pyc_macrostep_active_) return false;\n";
    for (auto &child : *children)
      out << "    if (!" << child.name
          << (child.leaf ? "_state->macrostep_ready()"
                         : "->pyc_macrostep_ready()")
          << ") return false;\n";
    out << "    return true;\n  }\n"
           "  void pyc_publish_macrostep() noexcept {\n"
           "    if (!pyc_macrostep_ready()) { DiscardNext(); return; }\n";
    for (auto &child : *children)
      out << "    " << child.name
          << (child.leaf ? "_state->commit_macrostep();"
                         : "->pyc_publish_macrostep();")
          << "\n";
    for (const auto &binding : ctx.sourceChecks().samplingBindings)
      if (binding.definition == definition)
        out << "    pyc_sampling_clock_" << binding.localOrdinal
            << " = pyc_sampling_wave_clock_" << binding.localOrdinal << ";\n";
    out << "    pyc_macrostep_active_ = false;\n"
           "    pyc_clear_check_snapshots();\n  }\n"
           "  void pyc_discard_macrostep() noexcept { DiscardNext(); }\n";
  }
  for (StringRef method : {"Xfer", "DiscardNext"}) {
    out << "  void " << method << "() noexcept {\n";
    SmallVector<const ChildInfo *> xferBatch;
    if (method == "Xfer" && causal)
      out << "    if (pyc_macrostep_active_) { pyc_publish_macrostep(); return; }\n";
    if (method == "DiscardNext") {
      out << "    pyc_clear_check_snapshots();\n";
      if (causal) {
        out << "    if (pyc_macrostep_active_) {\n";
        for (const auto &name : macroOutputs)
          out << "      " << name << " = pyc_saved_" << name << ";\n";
        out << "      pyc_macrostep_active_ = false;\n    }\n";
      }
    }
    for (auto &child : *children) {
      if (!child.leaf) {
        if (method == "Xfer" && xferDelegated.size() >= 2 &&
            llvm::is_contained(xferDelegated, child.op)) {
          xferBatch.push_back(&child);
          continue;
        }
        out << "    " << child.name << "->" << method << "();\n";
        continue;
      }
      if (method == "DiscardNext")
        out << "    " << child.name << "_state->discard();\n";
      else {
        SmallVector<std::string> q;
        if (isQueue(child.op)) {
          q = {child.name + "_ready.element(pyc_lane)",
               child.name + "_valid.element(pyc_lane)",
               child.name + "_output_tokens[pyc_lane]"};
        } else
          for (auto raw :
               child.bindings.owner->getAttrOfType<ArrayAttr>("output_names")) {
            auto n = id(cast<StringAttr>(raw).getValue());
            if (failed(n))
              return failure();
            q.push_back(child.name + "_" + *n + ".element(pyc_lane)");
          }
        auto kind = ctx.analysis.getPrimitiveKind(child.bindings.owner);
        std::string result;
        if (kind == "sync_mem" || kind == "sync_mem_dp") {
          unsigned reads = kind == "sync_mem_dp" ? 2 : 1;
          if (q.size() != 2 * reads)
            return child.op->emitOpError()
                   << "synchronous memory output layout mismatch";
          for (auto &pin : q)
            pin = "&" + pin;
          result = "{{" + join(ArrayRef<std::string>(q).take_front(reads), ", ") +
                   "}, {" +
                   join(ArrayRef<std::string>(q).drop_front(reads), ", ") + "}}";
        } else
          result = "{" + join(q, ", ") + "}";
        out << "    " << child.name
            << "_state->xfer([&](std::size_t pyc_lane) noexcept { return "
               "typename "
            << child.type << "::Outputs" << result << "; });\n";
      }
    }
    if (!xferBatch.empty()) {
      out << "    std::array<gfsim::WorkItem, " << xferBatch.size()
          << "> pyc_xfer_tasks{{\n";
      for (const ChildInfo *child : xferBatch)
        out << "      {" << child->name << ".get(), +[](void *instance) { "
            << "static_cast<typename decltype(" << child->name
            << ")::element_type *>(instance)->Xfer(); }},\n";
      out << "    }};\n"
             "    if (pyc_module_pool::instance().workers() > 1) "
             "pyc_module_pool::instance().run(pyc_xfer_tasks);\n"
             "    else if (pyc_work_executor_) "
             "pyc_work_executor_->run(pyc_xfer_tasks);\n"
             "    else for (auto task : pyc_xfer_tasks) "
             "task.work(task.instance);\n";
    }
    if (method == "Xfer") {
      emitCppSamplingXfer(ctx, definition, out);
      out << "    pyc_clear_check_snapshots();\n";
    }
    out << "  }\n";
  }
  out << "  void Reset() noexcept {\n";
  if (causal)
    out << "    DiscardNext();\n";
  out << "    pyc_clear_check_snapshots();\n    pyc_stage_sampling_reset();\n";
  WorkEmitter reset(ctx, definition, out, true);
  if (failed(reset.run()))
    return failure();
  out << "  }\nprivate:\n  gfsim::WorkExecutor *pyc_work_executor_;\n";
  if (observes)
    out << "  pyc_observation_sink *pyc_sink_ = nullptr;\n"
           "  std::size_t pyc_observation_base_ = 0;\n";
  out << "};\n";
  if (!formals.empty())
    out << "template <" << join(formals, ", ") << ">\n";
  auto family = names.cppFamilyClass + "<1" +
                (actuals.empty() ? "" : ", " + join(actuals, ", ")) + ">";
  out << "class " << names.cppClass
      << " final : public gfsim::SimModule {\npublic:\n  explicit "
      << names.cppClass
      << "(std::string instanceName, gfsim::WorkExecutor *executor = nullptr";
  if (observes)
    out << ", pyc_observation_sink *pyc_sink = nullptr, "
           "std::size_t pyc_observation_base = 0";
  out << ") "
         ": gfsim::SimModule(instanceName), "
         "pyc_implementation(std::make_shared<"
      << family << ">(std::move(instanceName), executor";
  if (observes)
    out << ", pyc_sink, pyc_observation_base";
  out << ")) {\n";
  if (bindRootInputs)
    out << "    pyc_bind_root_inputs();\n";
  if (cppHasRootChecks(ctx, definition) &&
      failed(emitCppCheckInstanceNames(ctx, out)))
    return failure();
  out << "  }\n";
  out << "  " << names.cppClass << "(const " << names.cppClass
      << " &) = delete;\n  " << names.cppClass << " &operator=(const "
      << names.cppClass << " &) = delete;\n";
  auto scalarPorts = [&](TypeRange types,
                         ArrayRef<Attribute> portNames) -> LogicalResult {
    for (auto [t, raw] : llvm::zip(types, portNames)) {
      auto p = ctx.cppType(t, definition);
      auto n = id(cast<StringAttr>(raw).getValue());
      if (failed(p) || failed(n))
        return failure();
      out << "  gfsim::wire<" << *p << "> " << *n << ";\n";
    }
    return success();
  };
  if (failed(scalarPorts(
          definition.getFunctionType().getInputs().take_front(scalarInputCount),
          definition.getInputNames().getValue().take_front(
              scalarInputCount))) ||
      failed(scalarPorts(scalarOutputTypes, scalarOutputNames)))
    return failure();
  SmallVector<std::string, 2> systemPins;
  auto rootKind = definition->getAttrOfType<StringAttr>("ac.root_kind");
  if (selectedRoot && ctx.sourceChecks().managedSampling && rootKind &&
      rootKind.getValue() == "system") {
    auto samples = ac::getSystemSampleInputs(definition);
    if (failed(samples))
      return failure();
    // Explicit controls sample their own verified physical endpoints. The
    // synthetic clock/reset pair belongs to the generated-clock System.
    if (samples->empty()) {
      auto domains = definition->getAttrOfType<DictionaryAttr>("ac.domain_inputs");
      for (StringRef role : {"clock", "reset"}) {
        auto ordinal = domains ? domains.getAs<IntegerAttr>(role) : IntegerAttr{};
        if (!ordinal || ordinal.getValue().uge(scalarInputCount))
          return definition.emitOpError("System has no verified sampling controls");
        auto pin = id(cast<StringAttr>(definition.getInputNames()[ordinal.getInt()]).getValue());
        if (failed(pin))
          return failure();
        systemPins.push_back(std::move(*pin));
      }
    }
  }
  auto bridge = [&](bool input) -> LogicalResult {
    auto types = input ? definition.getFunctionType().getInputs()
                       : definition.getFunctionType().getResults();
    auto portNames =
        input ? definition.getInputNames() : definition.getOutputNames();
    SmallVector<unsigned> indices;
    if (input)
      for (unsigned i = 0; i < scalarInputCount; ++i)
        indices.push_back(i);
    else
      indices = scalarOutputIndices;
    for (unsigned index : indices) {
      Type t = types[index];
      Attribute raw = portNames[index];
      auto n = id(cast<StringAttr>(raw).getValue());
      if (failed(n))
        return failure();
      if (isa<ac::TableType>(t)) {
        out << "    for (std::size_t pyc_lane = 0; pyc_lane < decltype(" << *n
            << ")::size; ++pyc_lane) ";
        if (input)
          out << "pyc_implementation->" << *n << ".element(pyc_lane) = " << *n
              << ".element(pyc_lane);\n";
        else
          out << *n << ".element(pyc_lane) = pyc_implementation->" << *n
              << ".element(pyc_lane);\n";
      } else if (input)
        out << "    pyc_implementation->" << *n << ".element(0) = " << *n
            << ";\n";
      else
        out << "    " << *n << " = pyc_implementation->" << *n
            << ".element(0);\n";
    }
    return success();
  };
  auto clockObject = [&](unsigned owner) -> FailureOr<std::string> {
    SmallVector<ac::InstanceOp> path;
    for (auto current = owner; clockPlan->occurrences[current].parent;
         current = *clockPlan->occurrences[current].parent)
      path.push_back(clockPlan->occurrences[current].allocation);
    std::string object = "pyc_implementation";
    for (auto allocation : llvm::reverse(path)) {
      auto name = id(
          allocation->getAttrOfType<StringAttr>("instance_name").getValue());
      if (failed(name))
        return failure();
      object += "->pyc_instance_" + *name;
    }
    return object;
  };
  SmallVector<unsigned> derivedSources;
  if (causal && selectedRoot)
    for (auto [index, source] : llvm::enumerate(clockPlan->sources))
      if (!source.rootInput)
        derivedSources.push_back(index);
  out << "  void Work() override {\n";
  if (causal && selectedRoot)
    out << "    if (pyc_macrostep_complete_) DiscardNext();\n"
           "    pyc_macrostep_failure_ = {};\n";
  if (failed(bridge(true)))
    return failure();
  if (bindRootInputs)
    out << "    pyc_bind_root_inputs();\n";
  if (causal && selectedRoot) {
    for (const auto &source : clockPlan->sources) {
      if (!source.rootInput)
        continue;
      auto name = id(cast<StringAttr>(definition.getInputNames()[*source.rootInput])
                         .getValue());
      if (failed(name))
        return failure();
      out << "    if (!" << *name << ".packed().isFullyKnown()) { "
             "pyc_fail_macrostep(\"unknown root clock level\"); return; }\n";
    }
    out << "    bool changed = false;\n"
           "    if (!pyc_capture_derived_levels(false, changed)) return;\n"
           "    auto seed = [&](const void *storage, std::size_t, bool &clock) {\n";
    for (const auto &occurrence : clockPlan->occurrences) {
      unsigned owner = &occurrence - clockPlan->occurrences.data();
      auto object = clockObject(owner);
      if (failed(object))
        return failure();
      auto ownerDefinition = occurrence.definition;
      for (Operation &op : ownerDefinition.getBody().front()) {
        auto instance = dyn_cast<ac::InstanceOp>(op);
        if (!instance)
          continue;
        auto bindings = ctx.analysis.bindInstance(instance, occurrence.bindings);
        if (failed(bindings))
          return failure();
        auto kind = ctx.analysis.getPrimitiveKind(bindings->owner);
        if (kind != "dff" && kind != "dffe")
          continue;
        auto source = ac::resolveHardwareClockSource(
            *clockPlan, instance.getInputs()[0], owner);
        auto name = id(instance.getInstanceName());
        if (failed(source) || failed(name))
          return failure();
        auto at = llvm::find(derivedSources, *source);
        if (at == derivedSources.end())
          continue;
        out << "      if (storage == " << *object << "->pyc_instance_" << *name
            << "_state.get()) clock = pyc_derived_levels_["
            << (at - derivedSources.begin()) << "];\n";
      }
    }
    out << "    };\n    try {\n";
    if (!systemPins.empty())
      out << "      pyc_system_clock.prepare(" << systemPins[0] << ", " << systemPins[1]
          << ", gfsim::ResetSemantics::" << (ctx.resetIfOne() ? "IfOne" : "Strict")
          << ");\n";
    out << "      pyc_implementation->pyc_begin_macrostep(seed);\n";
    for (const auto &sampling : ctx.sourceChecks().samplingOccurrences) {
      const auto &checkOwner =
          ctx.sourceChecks().owners[sampling.ownerOccurrence];
      SmallVector<Operation *> checkPath;
      for (const auto &step : checkOwner.path)
        checkPath.push_back(step.allocation);
      std::optional<unsigned> owner;
      for (auto [index, occurrence] : llvm::enumerate(clockPlan->occurrences)) {
        if (occurrence.definition != checkOwner.definition)
          continue;
        SmallVector<Operation *> path;
        for (auto current = static_cast<unsigned>(index);
             clockPlan->occurrences[current].parent;
             current = *clockPlan->occurrences[current].parent)
          path.push_back(clockPlan->occurrences[current].allocation);
        std::reverse(path.begin(), path.end());
        if (path == checkPath) {
          owner = index;
          break;
        }
      }
      if (!owner)
        return definition.emitOpError()
               << "sampling owner is outside clock-source plan";
      const auto &binding =
          ctx.sourceChecks().samplingBindings[sampling.bindingIndex];
      auto source =
          ac::resolveHardwareClockSource(*clockPlan, binding.clock, *owner);
      if (failed(source))
        return failure();
      auto at = llvm::find(derivedSources, *source);
      if (at == derivedSources.end())
        continue;
      auto object = clockObject(*owner);
      if (failed(object))
        return failure();
      out << "      " << *object << "->pyc_seed_sampling_" << binding.localOrdinal
          << "(0, pyc_derived_levels_[" << (at - derivedSources.begin()) << "]);\n";
    }
    out << "      for (unsigned wave = 0; wave <= " << clockPlan->maxWaveDepth
        << "; ++wave) {\n"
           "        pyc_implementation->pyc_work_wave();\n";
    if (cppHasRootChecks(ctx, definition))
      out << "        gfsim::SimFailureInfo failure;\n"
             "        if (!pyc_validate_checks(failure)) { pyc_macrostep_failure_ = failure; "
             "DiscardNext(); return; }\n";
    out << "        if (!pyc_implementation->pyc_advance_wave()) { "
           "pyc_fail_macrostep(\"incomplete causal wave\"); return; }\n"
           "        if (!pyc_capture_derived_levels(true, changed)) { DiscardNext(); return; }\n"
           "        if (!changed) {\n"
           "          pyc_implementation->pyc_settle_wave();\n"
           "          pyc_macrostep_complete_ = true;\n          return;\n        }\n"
           "      }\n"
           "      pyc_fail_macrostep(\"clock-source DAG wave bound exceeded\");\n"
           "    } catch (...) { DiscardNext(); throw; }\n";
  } else {
    if (systemPins.empty()) {
      out << "    pyc_implementation->Work();\n";
    } else {
      out << "    try {\n      pyc_implementation->Work();\n"
          << "      pyc_system_clock.prepare(" << systemPins[0] << ", " << systemPins[1]
          << ", gfsim::ResetSemantics::" << (ctx.resetIfOne() ? "IfOne" : "Strict")
          << ");\n    } catch (...) { DiscardNext(); throw; }\n";
    }
    if (failed(bridge(false)))
      return failure();
  }
  out << "  }\n  void Xfer() noexcept override {\n"
         "    pyc_implementation->Xfer();\n";
  if (!systemPins.empty())
    out << "    pyc_system_clock.commit();\n";
  if (causal && selectedRoot) {
    if (failed(bridge(false)))
      return failure();
    out << "    pyc_macrostep_complete_ = false;\n";
  }
  out << "  }\n  void DiscardNext() noexcept override {\n"
         "    pyc_implementation->DiscardNext();\n";
  if (!systemPins.empty())
    out << "    pyc_system_clock.discard();\n";
  if (causal && selectedRoot)
    out << "    pyc_macrostep_complete_ = false;\n";
  out << "  }\n";
  if (causal && selectedRoot)
    out << "  bool CanXfer() const noexcept override { return pyc_macrostep_complete_ "
           "&& pyc_implementation->pyc_macrostep_ready(); }\n";
  out << "  void Reset() noexcept override {\n";
  if (causal)
    out << "    pyc_macrostep_failure_ = {};\n";
  if (failed(bridge(true)))
    return failure();
  if (bindRootInputs)
    out << "    pyc_bind_root_inputs();\n";
  out << "    pyc_implementation->Reset();\n";
  if (!systemPins.empty())
    out << "    pyc_system_clock.reset();\n";
  out << "  }\n  bool HasWork() const "
         "noexcept "
         "override { return true; }\n";
  if (cppHasRootChecks(ctx, definition)) {
    if (failed(emitCppRootCheckValidator(ctx, out)))
      return failure();
  } else if (causal && selectedRoot) {
    out << "  bool pyc_validate_checks(gfsim::SimFailureInfo &failure) const noexcept {\n"
           "    failure = pyc_macrostep_failure_; return failure.code.empty();\n  }\n";
  } else if (!ctx.sourceChecks().owners.empty() &&
             ctx.sourceChecks().owners.front().definition == definition) {
    out << "  bool pyc_validate_checks(gfsim::SimFailureInfo &) const noexcept "
           "{ return true; }\n";
  }
  out << "private:\n";
  if (causal)
    out << "  gfsim::SimFailureInfo pyc_macrostep_failure_{};\n";
  if (causal && selectedRoot) {
    out << "  bool pyc_macrostep_complete_ = false;\n"
           "  std::array<bool, " << derivedSources.size() << "> pyc_derived_levels_{};\n"
           "  void pyc_fail_macrostep(std::string_view message) noexcept {\n"
           "    pyc_macrostep_failure_ = {gfsim::SimFailurePhase::Check, "
           "\"runtime_failure\", message, {}, {}, {}};\n"
           "    DiscardNext();\n  }\n"
           "  bool pyc_capture_derived_levels(bool compare, bool &changed) noexcept {\n"
           "    changed = false;\n";
    for (auto [ordinal, index] : llvm::enumerate(derivedSources)) {
      const auto &source = clockPlan->sources[index];
      if (!isa_and_nonnull<ac::InstanceOp>(source.storage))
        return definition.emitOpError()
               << "native derived clock requires finalized register storage";
      auto object = clockObject(source.storageOwnerOccurrence);
      auto storage = id(
          source.storage->getAttrOfType<StringAttr>("instance_name").getValue());
      if (failed(object) || failed(storage))
        return failure();
      out << "    { const auto level = gfsim::extract<1>(" << *object
          << "->pyc_instance_" << *storage << "_state->wave_current(0).q.packed(), "
          << source.bitOffset << ");\n"
             "      if (!level.isFullyKnown()) { "
             "pyc_fail_macrostep(\"derived clock is unknown\"); return false; }\n"
             "      const bool next = level.value().toBool();\n"
             "      changed |= compare && next != pyc_derived_levels_["
          << ordinal << "];\n      pyc_derived_levels_[" << ordinal << "] = next;\n    }\n";
    }
    out << "    return true;\n  }\n";
  }
  if (bindRootInputs) {
    out << "  void pyc_bind_root_inputs() noexcept {\n";
    for (unsigned index = scalarInputCount;
         index < definition.getFunctionType().getNumInputs(); ++index) {
      auto type =
          ctx.cppType(definition.getFunctionType().getInput(index), definition);
      auto name =
          id(cast<StringAttr>(definition.getInputNames()[index]).getValue());
      if (failed(type) || failed(name))
        return failure();
      auto initial = cast<IntegerAttr>(
          layout->rootInputDefaults[index - scalarInputCount]);
      if (initial.getValue().isZero()) {
        // Family ports flatten Table axes into element lanes. Initialize the
        // complete column, including nominal leaves with explicit constructors.
        out << "    pyc_implementation->" << *name
            << " = decltype(pyc_implementation->" << *name << ")::known({});\n";
      } else {
        // Nonzero defaults are admitted only for scalar availability companions.
        out << "    pyc_implementation->" << *name << ".element(0) = gfsim::wire<"
            << *type << ">::known(" << *type << "{" << initial.getInt()
            << "});\n";
      }
    }
    out << "  }\n";
  }
  if (cppHasRootChecks(ctx, definition))
    out << "  std::array<std::string, " << ctx.sourceChecks().checks.size()
        << "> pyc_check_instances_;\n";
  if (!systemPins.empty())
    out << "  pyc_system_sampled_clock pyc_system_clock;\n";
  out << "  std::shared_ptr<" << family << "> pyc_implementation;\n};\n";
  if (!names.cppNamespace.empty())
    out << "} // namespace " << names.cppNamespace << "\n";
  return success();
}
} // namespace acir::compiler
