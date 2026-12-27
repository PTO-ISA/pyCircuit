// SPDX-License-Identifier: BSD-3-Clause
#include "pycircuit/Analysis/GFIR/ConstructionPlan.h"
#include "Dialect/ACIR/ACIRSourceContracts.h"
#include "pycircuit/Analysis/Common/Construction.h"
#include "pycircuit/Dialect/ACIR/ACIROps.h"
#include "llvm/ADT/DenseSet.h"
#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/ScopeExit.h"
#include "llvm/ADT/StringSwitch.h"
#include <limits>

using namespace mlir;

namespace acir::gfir {
namespace {

bool selection(Operation *op) {
  auto get = dyn_cast_or_null<ac::StaticGetOp>(op);
  return get && get.getKind() == "select";
}

size_t mappingSize(ac::StaticGetOp get) {
  return get.getKind() == "literal" ? get.getValues().size()
                                    : get.getIndices().size();
}

StringAttr text(ArrayAttr expr, size_t index) {
  return expr && index < expr.size() ? dyn_cast<StringAttr>(expr[index])
                                     : StringAttr();
}

StringRef tag(ArrayAttr expr) {
  auto name = text(expr, 0);
  return name ? name.getValue() : StringRef();
}

using Environment = DenseMap<StringAttr, Value>;
using Integers = SmallVector<Attribute, 4>;

// Scalar operands are a suffix of static_bind, or all operands of a
// loop, branch or yield. Check lexical SSA versions before interpreting
// any coordinate, including in regions with an empty iteration domain.
LogicalResult checkInputs(Operation *op, ArrayRef<Attribute> names,
                          const Environment &scope, unsigned offset = 0) {
  if (offset + names.size() != op->getNumOperands())
    return op->emitOpError("expected one operand per construction variable");
  DenseSet<StringAttr> seen;
  for (auto [i, item] : llvm::enumerate(names)) {
    auto name = dyn_cast<StringAttr>(item);
    auto value = op->getOperand(offset + i);
    if (!name || !seen.insert(name).second || !value.getType().isInteger(64) ||
        scope.lookup(name) != value)
      return op->emitOpError("expected the current construction SSA value of ")
             << item;
  }
  return success();
}

// Instance, template and endpoint identities are all scoped to one parent.
// Do not clone definitions or infer a site from a run of similar operations.
class Binder {
public:
  explicit Binder(ModuleOp module) : body(module.getBody().front()) {}
  FailureOr<ConstructionPlan> run();

private:
  Block &body;
  ConstructionPlan plan;
  analysis::ConstructionContext work;
  std::vector<unsigned> axes;
  SmallVector<Operation *> pending;
  DenseMap<StringAttr, InstanceOp> instances;
  DenseMap<StringAttr, SmallVector<Operation *, 3>> calls;
  DenseMap<Operation *, CallOp> instanceBindings;
  DenseSet<Operation *> capturedInstances;
  DenseMap<Operation *, Environment> inputs;
  DenseMap<Operation *, unsigned> visits;
  DenseSet<Operation *> entered;
  DenseSet<StringAttr> indices;
  LogicalResult assign(Operation *op, const ConstructionDomain &domain);
  LogicalResult region(Operation *control, uint64_t count, unsigned depth,
                       Environment &outer);
  LogicalResult capture(StaticBindOp bind, uint64_t count, Environment &scope);
  FailureOr<Attribute> evaluate(Operation *site, Attribute expression,
                                unsigned depth = 0);
  LogicalResult loop(StaticForOp op, unsigned parent);
  LogicalResult execute(Block &block, unsigned coordinate, Integers &yield);
  LogicalResult validateMapping(StaticBindOp bind, unsigned lane);
  LogicalResult propagate();
  LogicalResult check(ac::StaticGetOp get, analysis::ConstructionQueries &queries);
};

LogicalResult Binder::assign(Operation *op, const ConstructionDomain &domain) {
  if (auto existing = plan.domain(op)) {
    if (*existing != domain)
      return op->emitOpError("incompatible static construction domains");
    return success();
  }
  if (failed(work.charge(op->getLoc(), domain.active.size())))
    return failure();
  plan.domains.try_emplace(op, domain);
  pending.push_back(op);
  return success();
}

LogicalResult Binder::capture(StaticBindOp bind, uint64_t count,
                              Environment &scope) {
  ConstructionDomain domain{axes, {}};
  for (int32_t position : bind.getActive()) {
    if (position < 0 || uint64_t(position) >= count ||
        (!domain.active.empty() && unsigned(position) <= domain.active.back()))
      return bind.emitOpError("active coordinates must be ordered, unique and in range");
    domain.active.push_back(position);
  }
  auto names = bind->getAttrOfType<ArrayAttr>("names");
  if (!names || names.size() > bind->getNumOperands())
    return bind.emitOpError("invalid construction variable names");
  auto hardware = bind->getNumOperands() - names.size();
  if (failed(checkInputs(bind, names.getValue(), scope, hardware)))
    return failure();
  for (Attribute name : names) {
    auto id = cast<StringAttr>(name);
    inputs[bind][id] = scope.lookup(id);
  }
  if (hardware && domain.active.empty())
    return bind.emitOpError("inactive construction cannot own hardware");
  if (auto symbol = bind.getInstanceAttr()) {
    auto peers = calls.find(symbol.getAttr());
    if (hardware || domain.active.empty() || bind->getNumResults() ||
        peers == calls.end() || peers->second.size() != 1)
      return bind.emitOpError("expected one local zero-output instance");
    auto call = cast<CallOp>(peers->second.front());
    if (call.getInterfaceAttr() || call->getNumResults() ||
        !capturedInstances.insert(call).second)
      return bind.emitOpError("expected a unique zero-output module call");
    instanceBindings.try_emplace(bind, call);
    return assign(call, domain);
  }
  if (bind->getNumResults()) {
    auto target = bind.getTargets().size() == 1
                      ? dyn_cast<ArrayAttr>(bind.getTargets()[0]) : ArrayAttr();
    auto name = text(target, 1);
    if (hardware || bind->getNumResults() != 1 || tag(target) != "name" ||
        !name || indices.contains(name))
      return bind.emitOpError("expected one local construction integer target");
    scope[name] = bind->getResult(0);
  } else if (!hardware && !domain.active.empty()) {
    return bind.emitOpError("active construction needs a hardware or integer result");
  }
  for (Value value : bind->getOperands().take_front(hardware)) {
    auto *op = value.getDefiningOp();
    if (value.getType().isInteger(64) || !op || op->getBlock() != &body ||
        (!isa<CallOp>(op) && (!isMemoryEffectFree(op) || op->getNumRegions())))
      return bind.emitOpError("expected a module graph hardware template");
    if (failed(assign(op, domain)))
      return failure();
  }
  return success();
}

LogicalResult Binder::region(Operation *control, uint64_t count, unsigned depth,
                             Environment &outer) {
  if (depth > 128)
    return control->emitOpError("construction regions nested too deeply");
  auto loop = dyn_cast<StaticForOp>(control);
  SmallVector<Attribute> expected;
  if (loop) {
    auto extent = loop.getCountAttr().getInt();
    constexpr uint64_t limit = std::numeric_limits<int32_t>::max();
    if (extent < 0 || uint64_t(extent) > limit ||
        (extent && count > limit / uint64_t(extent)))
      return loop.emitOpError("construction range exceeds coordinate capacity");
    count *= extent;
    axes.push_back(extent);
    if (outer.count(loop.getIndexAttr()) || !indices.insert(loop.getIndexAttr()).second)
      return loop.emitOpError("construction loop index shadows an enclosing value");
    DenseSet<Attribute> names;
    names.insert(loop.getIndexAttr());
    for (Attribute item : loop.getIterArgs()) {
      auto pair = dyn_cast<ArrayAttr>(item);
      if (!pair || pair.size() != 2 || !isa<StringAttr>(pair[0]) ||
          !isa<ac::MathIntAttr>(pair[1]) || !names.insert(pair[0]).second)
        return loop.emitOpError("expected distinct integer iteration arguments");
      expected.push_back(pair[0]);
    }
  } else {
    auto names = control->getAttrOfType<ArrayAttr>("names");
    if (!names)
      return control->emitOpError("missing static branch variable names");
    llvm::append_range(expected, names);
  }
  const bool top = depth == 0;
  if (top && (control->getNumOperands() || control->getNumResults()))
    return control->emitOpError("outer construction loop must be closed");
  if (!top && (control->getNumResults() != expected.size() ||
               control->getNumOperands() != expected.size()))
    return control->emitOpError("construction input/result arity differs from carry");
  if (!top && failed(checkInputs(control, expected, outer)))
    return failure();
  if (!loop)
    for (Attribute name : expected) {
      auto id = cast<StringAttr>(name);
      inputs[control][id] = outer.lookup(id);
    }
  auto pop = llvm::scope_exit([&] {
    if (loop) {
      axes.pop_back();
      indices.erase(loop.getIndexAttr());
    }
  });
  for (Region &region : control->getRegions()) {
    if (!region.hasOneBlock() || region.front().empty() ||
        !isa<StaticYieldOp>(region.front().back()))
      return control->emitOpError("construction region must end in a static yield");
    auto yield = cast<StaticYieldOp>(region.front().back());
    if (yield.getNames().getValue() != ArrayRef<Attribute>(expected))
      return yield.emitOpError("static yield does not match the iteration arguments");
    auto &block = region.front();
    if (block.getNumArguments() != (loop ? expected.size() + 1 : 0) ||
        !llvm::all_of(block.getArgumentTypes(), [](Type t) { return t.isInteger(64); }))
      return control->emitOpError("invalid construction block arguments");
    Environment scope(outer);
    if (loop) {
      scope[loop.getIndexAttr()] = block.getArgument(0);
      for (auto [i, name] : llvm::enumerate(expected))
        scope[cast<StringAttr>(name)] = block.getArgument(i + 1);
    }
    for (Operation &op : region.front()) {
      if (&op == yield.getOperation())
        break;
      if (auto bind = dyn_cast<StaticBindOp>(op)) {
        if (failed(capture(bind, count, scope)))
          return failure();
      } else if (isa<StaticForOp, StaticIfOp>(op)) {
        if (failed(this->region(&op, count, depth + 1, scope)))
          return failure();
      } else {
        return op.emitOpError("unexpected operation in construction region");
      }
    }
    if (failed(checkInputs(yield, expected, scope)))
      return failure();
    for (auto [name, value] : outer)
      if (scope.lookup(name) != value && !indices.contains(name) &&
          !llvm::is_contained(expected, Attribute(name)))
        return control->emitOpError("modified construction variable missing from yield: ")
               << name;
  }
  if (!top)
    for (auto [i, name] : llvm::enumerate(expected))
      outer[cast<StringAttr>(name)] = control->getResult(i);
  return success();
}

// The descriptor stores expression syntax, while the typed SSA operand at
// this lexical use selects the binding. Integers stay mathematical throughout
// the replay. The i64 handles never truncate wide constants or intermediates.
FailureOr<Attribute> Binder::evaluate(Operation *site, Attribute expression,
                                      unsigned depth) {
  if (depth > 128)
    return site->emitOpError("construction expression nested too deeply");
  if (failed(work.charge(site->getLoc())))
    return failure();
  auto tree = dyn_cast_or_null<ArrayAttr>(expression);
  auto kind = tag(tree);
  if (!tree || tree.size() < 2 || kind.empty())
    return site->emitOpError("invalid construction expression");
  auto loc = site->getLoc();
  if (kind == "name" || kind == "integer" || kind == "bool") {
    auto spelling = text(tree, 1);
    if (tree.size() != 2 || !spelling)
      return site->emitOpError("invalid construction scalar");
    if (kind == "name") {
      auto value = inputs[site].lookup(spelling);
      if (value)
        if (Attribute result = work.lookup(value))
          return result;
      return site->emitOpError("unbound construction scalar ") << spelling;
    }
    if (kind == "bool") {
      if (spelling.getValue() != "true" && spelling.getValue() != "false")
        return site->emitOpError("invalid construction bool");
      return Attribute(BoolAttr::get(site->getContext(), spelling.getValue() == "true"));
    }
    auto number = ac::detail::parseMathIntAttr(
        site->getContext(), spelling.getValue(), [&] { return site->emitOpError(); });
    if (failed(number))
      return failure();
    return Attribute(*number);
  }
  auto opcode = llvm::StringSwitch<StringRef>(kind)
      .Case("Add", "add").Case("Sub", "sub").Case("Mult", "mul")
      .Case("FloorDiv", "floordiv").Case("Mod", "mod")
      .Case("LShift", "shl").Case("RShift", "shr")
      .Case("BitAnd", "and_bits").Case("BitOr", "or_bits")
      .Case("BitXor", "xor_bits").Case("Eq", "eq").Case("NotEq", "ne")
      .Case("Lt", "lt").Case("LtE", "le").Case("Gt", "gt").Case("GtE", "ge")
      .Case("Not", "not").Case("USub", "neg").Case("Invert", "invert")
      .Case("And", "and_bool").Case("Or", "or_bool").Default("");
  if (opcode.empty())
    return site->emitOpError("cannot prove construction expression using ") << kind;
  auto value = evaluate(site, tree[1], depth + 1);
  if (failed(value))
    return failure();
  if (tree.size() == 2)
    return work.unary(loc, opcode, *value);
  if (tree.size() > 3 && kind != "And" && kind != "Or")
    return site->emitOpError("expected a binary construction expression");
  for (Attribute item : tree.getValue().drop_front(2)) {
    auto rhs = [&] { return evaluate(site, item, depth + 1); };
    value = work.binary(loc, opcode, *value, rhs);
    if (failed(value))
      return failure();
  }
  return *value;
}

LogicalResult Binder::loop(StaticForOp op, unsigned parent) {
  Integers carry;
  bool first = entered.insert(op).second;
  for (auto [i, item] : llvm::enumerate(op.getIterArgs())) {
    auto initial = cast<ArrayAttr>(item)[1];
    // An inner loop's initial snapshot describes only the first entry.
    // On subsequent entries the enclosing iteration supplies its SSA value.
    auto value = op->getNumOperands() ? work.lookup(op->getOperand(i)) : initial;
    if (!value || (first && value != initial))
      return op.emitOpError("inconsistent initial construction integer ")
             << cast<ArrayAttr>(item)[0];
    carry.push_back(value);
  }
  auto &block = op.getBody().front();
  unsigned extent = op.getCountAttr().getInt();
  auto step = [&](uint64_t index, ArrayRef<Attribute> input,
                  SmallVectorImpl<Attribute> &output) -> LogicalResult {
    if (failed(work.bind(block.getArgument(0), work.literal(op.getContext(), index))))
      return failure();
    for (auto [i, value] : llvm::enumerate(input))
      if (failed(work.bind(block.getArgument(i + 1), value)))
        return failure();
    Integers next;
    if (failed(execute(block, parent * extent + index, next)))
      return failure();
    llvm::append_range(output, next);
    return success();
  };
  if (failed(work.forRange(op.getLoc(), extent, carry, step)))
    return failure();
  for (auto [i, value] : llvm::enumerate(op->getResults()))
    if (failed(work.bind(value, carry[i])))
      return failure();
  return success();
}

LogicalResult Binder::execute(Block &block, unsigned coordinate, Integers &yield) {
  for (Operation &op : block) {
    if (failed(work.charge(op.getLoc())))
      return failure();
    if (auto nested = dyn_cast<StaticForOp>(op)) {
      if (failed(loop(nested, coordinate)))
        return failure();
    } else if (auto branch = dyn_cast<StaticIfOp>(op)) {
      auto predicate = evaluate(&op, branch.getCondition());
      Integers selected;
      auto take = [&](bool yes) {
        return execute(op.getRegion(yes ? 0 : 1).front(), coordinate, selected);
      };
      if (failed(predicate) || failed(work.branch(op.getLoc(), *predicate, take)))
        return failure();
      for (auto [i, value] : llvm::enumerate(op.getResults()))
        if (failed(work.bind(value, selected[i])))
          return failure();
    } else if (auto bind = dyn_cast<StaticBindOp>(op)) {
      unsigned lane = visits[&op]++;
      if (lane >= bind.getActive().size() ||
          unsigned(bind.getActive()[lane]) != coordinate)
        return op.emitOpError("active coordinates disagree with static control at ")
               << coordinate;
      if (op.getNumResults()) {
        auto result = evaluate(&op, bind.getExpression());
        if (failed(result))
          return failure();
        if (!isa<ac::MathIntAttr>(*result))
          return op.emitOpError("construction assignment requires an integer");
        if (failed(work.bind(op.getResult(0), *result)))
          return failure();
      } else if (failed(validateMapping(bind, lane))) {
        return failure();
      }
    } else {
      // Structural verification guarantees the terminal static_yield.
      for (Value operand : op.getOperands()) {
        auto result = work.lookup(operand);
        if (!result)
          return op.emitOpError("missing construction yield value");
        yield.push_back(result);
      }
    }
  }
  return success();
}

// Check scalar materializations whose source expression can be bound
// directly. In particular a conditional increment can corrupt a Queue's
// bitmap offset without changing the set of active Queue instances.
LogicalResult Binder::validateMapping(StaticBindOp bind, unsigned lane) {
  auto expression = bind.getExpression();
  auto status = instanceBindings.lookup(bind);
  Value first = status ? Value() : bind->getOperand(0);
  if (auto get = first ? first.getDefiningOp<ac::StaticGetOp>() : ac::StaticGetOp();
      get && get.getKind() == "literal") {
    auto result = evaluate(bind, expression);
    if (failed(result))
      return failure();
    if (*result != get.getValues()[lane])
      return bind.emitOpError("construction literal disagrees with SSA at lane ") << lane;
  }
  if (!status)
    status = first.getDefiningOp<CallOp>();
  if (status && !status.getInterfaceAttr()) {
    // A single target names the instance after its actual array element.
    // Tuple assignments use the callee in source order (even when two
    // syntactic sites alternate, or Work visits them in reverse order).
    auto instance = instances.lookup(status.getReceiverAttr().getRootReference());
    auto name = instance.getSymNameAttr();
    std::optional<uint64_t> element;
    if (bind.getTargets().size() == 1) {
      auto target = dyn_cast<ArrayAttr>(bind.getTargets()[0]);
      if (tag(target) == "index" && target.size() == 3) {
        auto base = dyn_cast<ArrayAttr>(target[1]);
        if (tag(base) == "name" && text(base, 1)) {
          auto index = evaluate(bind, target[2]);
          if (failed(index))
            return failure();
          auto number = work.integer(bind.getLoc(), *index);
          if (failed(number))
            return failure();
          name = text(base, 1);
          element = *number;
        }
      } else if (tag(target) == "name" && text(target, 1)) {
        name = text(target, 1);
      }
    } else if (tag(expression) == "call" && expression.size() > 1) {
      auto callee = dyn_cast<ArrayAttr>(expression[1]);
      if (tag(callee) == "name" && text(callee, 1))
        name = text(callee, 1);
      else if (tag(callee) == "field" && text(callee, 2))
        name = text(callee, 2);
    }
    plan.instanceGroups.back().push_back({instance, lane, name, element});
    return success();
  }
  if (!status || !status.getInterfaceAttr() ||
      status.getInterfaceAttr().getValue() != "raw_status")
    return success();
  if (tag(expression) != "call" || expression.size() < 2)
    return bind.emitOpError("expected a Queue construction expression");
  auto args = expression.getValue().drop_front(2);
  for (auto *peer : calls[status.getReceiverAttr().getRootReference()]) {
    auto method = cast<CallOp>(peer).getInterfaceAttr();
    if (!method || !peer->getNumOperands())
      continue;
    auto get = peer->getOperand(0).getDefiningOp<ac::StaticGetOp>();
    if (!get || get.getKind() != "extract")
      continue;
    bool push = method.getValue() == "raw_in";
    unsigned position = push ? 0 : 2;
    StringRef keyword = push ? "in_valid" : "out_ready";
    ArrayAttr pin;
    for (auto [i, item] : llvm::enumerate(args)) {
      auto arg = dyn_cast<ArrayAttr>(item);
      if (tag(arg) != "keyword") {
        if (i == position)
          pin = arg;
      } else if (arg.size() == 3 && text(arg, 1) &&
                 text(arg, 1).getValue() == keyword) {
        pin = dyn_cast<ArrayAttr>(arg[2]);
      }
    }
    auto slice = tag(pin) == "index" && pin.size() == 3
                     ? dyn_cast<ArrayAttr>(pin[2]) : ArrayAttr();
    if (tag(slice) != "slice" || slice.size() != 4)
      return bind.emitOpError("cannot verify indexed Queue pin ") << keyword;
    auto low = evaluate(bind, slice[1]);
    auto high = evaluate(bind, slice[2]);
    if (failed(low) || failed(high))
      return failure();
    auto source = plan.domain(get) ? lane : 0;
    if (source >= get.getIndices().size())
      return bind.emitOpError("missing Queue pin mapping at construction lane ") << lane;
    uint64_t offset = get.getIndices()[source];
    if (*low != work.literal(bind.getContext(), offset) ||
        *high != work.literal(bind.getContext(), offset + 1))
      return bind.emitOpError("Queue pin offset disagrees with SSA at lane ") << lane;
  }
  return success();
}

LogicalResult Binder::propagate() {
  // One Queue declaration may have three graph calls. In particular, the
  // captured status alone must also index both request paths.
  for (unsigned i = 0; i < pending.size(); ++i) {
    auto call = dyn_cast<CallOp>(pending[i]);
    if (!call)
      continue;
    auto receiver = call.getReceiverAttr();
    if (!receiver || !receiver.getNestedReferences().empty())
      return call.emitOpError("construction requires a direct instance");
    auto name = receiver.getRootReference();
    auto instance = instances.lookup(name);
    if (!instance)
      return call.emitOpError("missing construction instance");
    auto domain = *plan.domain(call);
    if (failed(assign(instance, domain)))
      return failure();
    for (Operation *peer : calls[name]) {
      auto method = cast<CallOp>(peer).getInterfaceAttr();
      if (method && method.getValue() != "raw_in" &&
          method.getValue() != "raw_out" && method.getValue() != "raw_status")
        return peer->emitOpError("indexed Method calls are not supported");
      if (failed(assign(peer, domain)))
        return failure();
    }
  }

  // Mark only computations downstream of a lane-varying value. A scalar
  // constant, external call or global bitmap built from scalar selectors
  // stays shared even when a hundred template lanes consume it.
  DenseSet<Operation *> varying;
  SmallVector<Operation *> queue;
  auto mark = [&](Operation *op) {
    if (varying.insert(op).second)
      queue.push_back(op);
  };
  for (Operation *op : pending)
    mark(op);
  for (auto get : body.getOps<ac::StaticGetOp>())
    if (mappingSize(get) > 1)
      mark(get);
  while (!queue.empty()) {
    auto *op = queue.pop_back_val();
    for (Operation *user : op->getUsers())
      if (user->getBlock() == &body && user->getNumResults() &&
          !user->getNumRegions() && !isa<CallOp>(user) && !selection(user) &&
          isMemoryEffectFree(user))
        mark(user);
  }

  // Walk back from explicit roots. A select indexes a *different* producer
  // domain, whose capture is authoritative even for forward references.
  for (unsigned i = 0; i < pending.size(); ++i) {
    auto *op = pending[i];
    if (selection(op))
      continue;
    for (auto operand : op->getOperands()) {
      auto *source = operand.getDefiningOp();
      if (!source || !varying.contains(source))
        continue;
      // Inserting into domains can rehash it. Never hold a borrowed domain
      // across another insertion.
      auto domain = *plan.domain(op);
      if (failed(assign(source, domain)))
        return failure();
    }
  }
  return success();
}

LogicalResult Binder::check(ac::StaticGetOp get,
                            analysis::ConstructionQueries &queries) {
  if (mappingSize(get) != plan.lanes(get))
    return get.emitOpError("mapping length differs from the construction domain");
  if (get.getKind() == "select") {
    const auto *target = plan.domain(get);
    bool identity = target && get.getDrivers().size() == 1;
    const ConstructionDomain *origin = nullptr;
    for (auto [lane, source] : llvm::enumerate(get.getSources())) {
      auto *op = get.getDrivers()[source].getDefiningOp();
      auto index = unsigned(get.getIndices()[lane]);
      if (index >= plan.lanes(op))
        return get.emitOpError("source index out of range at construction lane ")
               << lane;
      origin = plan.domain(op);
      identity = identity && origin &&
                 origin->active[index] == target->active[lane];
    }
    // Explicit reshapes (e.g. a 2-D mesh indexed by a flat router) keep
    // their map. Direct index transfer requires equal bounds on every axis.
    if (identity && origin && origin->extents.size() == target->extents.size() &&
        origin->extents != target->extents)
      return get.emitOpError("same-index connection requires equal loop ranges");
    return success();
  }
  auto result = queries.layout(get.getResult().getType(), {}, get);
  if (failed(result))
    return failure();
  auto width = (*result)->width;
  if (get.getKind() == "literal") {
    for (auto attr : get.getValues()) {
      llvm::APSInt value(cast<ac::MathIntAttr>(attr).getCanonicalValue());
      if (value.isNegative() || value.getActiveBits() > width)
        return get.emitOpError("construction literal does not fit result width");
    }
    return success();
  }
  auto input = queries.layout(get.getDrivers().front().getType(), {}, get);
  if (failed(input))
    return failure();
  if (width > (*input)->width ||
      llvm::any_of(get.getIndices(), [&](int32_t low) {
        return uint64_t(low) > (*input)->width - width;
      }))
    return get.emitOpError("construction extract exceeds input width");
  return success();
}

FailureOr<ConstructionPlan> Binder::run() {
  for (Operation &op : body) {
    if (auto instance = dyn_cast<InstanceOp>(op)) {
      instances.try_emplace(instance.getSymNameAttr(), instance);
    } else if (auto call = dyn_cast<CallOp>(op)) {
      if (auto ref = call.getReceiverAttr())
        calls[ref.getRootReference()].push_back(&op);
    }
  }
  // Graph declarations and calls may follow the loop that binds them.
  for (Operation &op : body) {
    if (isa<StaticForOp>(op)) {
      Environment outer;
      if (failed(region(&op, 1, 0, outer)))
        return failure();
    } else if (isa<StaticYieldOp, StaticBindOp, StaticIfOp>(op)) {
      return op.emitOpError("expected a containing construction loop");
    }
  }
  if (failed(propagate()))
    return failure();
  analysis::ConstructionQueries queries(*body.getParentOp()->getBlock());
  for (Operation &op : body) {
    if (auto get = dyn_cast<ac::StaticGetOp>(op))
      if (failed(check(get, queries)))
        return failure();
    if (selection(&op))
      continue;
    for (Value value : op.getOperands()) {
      auto *source = plan.domain(value.getDefiningOp());
      if (source && !plan.domain(&op))
        return op.emitOpError("indexed value requires a selected construction lane");
    }
  }
  // Validate the region against its serialized coordinate tables. A branch
  // can be changed independently of the cached masks when re-reading IR.
  for (auto root : body.getOps<StaticForOp>()) {
    plan.instanceGroups.emplace_back();
    if (failed(loop(root, 0)))
      return failure();
    auto checked = root->walk([&](StaticBindOp bind) {
      if (visits.lookup(bind) == bind.getActive().size())
        return WalkResult::advance();
      bind.emitOpError("construction declares active coordinates in a skipped branch");
      return WalkResult::interrupt();
    });
    if (checked.wasInterrupted())
      return failure();
  }
  return std::move(plan);
}

} // namespace

FailureOr<ConstructionPlan> bindConstruction(ModuleOp module) {
  return Binder(module).run();
}
} // namespace acir::gfir
