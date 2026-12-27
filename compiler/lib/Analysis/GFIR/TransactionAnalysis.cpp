#include "Analysis/GFIR/TransactionAnalysis.h"
#include "pycircuit/Analysis/GFIR/ConnectionPlan.h"
#include "pycircuit/Analysis/GFIR/ConstructionPlan.h"
#include "pycircuit/Dialect/ACIR/ACIRDialect.h"
#include "pycircuit/Dialect/ACIR/ACIROps.h"
#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/SmallPtrSet.h"
#include "mlir/IR/SymbolTable.h"

using namespace mlir;

namespace acir::gfir {

bool WriteRegion::disjoint(const WriteRegion &other) const {
  auto separate = [](ArrayAttr a, ArrayAttr b) {
    if (a && b)
      for (auto [left, right] : llvm::zip(a, b))
        if (left != right)
          return true;
    // Identical paths and prefix paths include at least one common leaf.
    return false;
  };
  if (separate(fields, other.fields))
    return true;
  if (!indexed || !other.indexed || fields != other.fields)
    return false;
  return (row && other.row && row != other.row) || separate(rowFields, other.rowFields);
}

namespace {

using Literal = analysis::Literal;
using Path = analysis::Conditions::Id;
using Key = TransactionAnalysis::IndexKey;
using Budget = ac::detail::SourceCheckBudget;
using Kind = BoundEffect::Kind;
using Lanes = ArrayRef<unsigned>;

// Only formals and values whose identity survives a call need a binding.
// Local results in different calls must never compare equal by SSA name.
struct Frame {
  unsigned owner;
  unsigned number;
  Lanes lanes;
  llvm::DenseMap<Value, Literal> values;
  struct Actual { StateKey state; Lanes lanes; };
  llvm::DenseMap<unsigned, Actual> formals;
  std::optional<unsigned> caller;
};

class AnalysisSession {
public:
  AnalysisSession(StructuredProgram &p, Budget &b)
      : program(p), hierarchy(*p.hierarchy), budget(b) {}
  LogicalResult run();

private:
  llvm::DenseMap<std::pair<unsigned, ArrayAttr>, llvm::SmallDenseSet<StringAttr, 2>> reports;
  StructuredProgram &program;
  const StructuredHierarchy &hierarchy;
  Budget &budget;
  TransactionAnalysis result;
  llvm::DenseMap<Operation *, unsigned> summary;
  llvm::DenseMap<Key, unsigned> initial;
  llvm::DenseMap<std::pair<unsigned, Value>, Literal> graphValues;
  SmallVector<Key> stateOrder;
  // The transaction owns the union of writes on all arms. Only reaching
  // versions are path-local. Save the entry version of touched keys only.
  using Versions = llvm::DenseMap<Key, ReachingWrite>;
  Versions versions;
  // A Method's index argument can bind to a different literal at each
  // call. Hold only the known rows until indexWrites records this Rule.
  llvm::DenseMap<unsigned, uint64_t> fixedRows;
  Versions *branchEntry = nullptr;
  llvm::DenseSet<Key> written;
  unsigned atoms = 0;
  unsigned frames = 0;

  StructuredDefinition &definition(unsigned owner) {
    return program.definitions[hierarchy.occurrences[owner].definition];
  }
  BoundTransaction &transaction() { return result.transactions.back(); }
  BoundEffect &record(Kind kind, Operation *site, Frame &frame, Path path,
                      Operation *target = nullptr) {
    auto &effects = transaction().effects;
    effects.push_back({kind, site, frame.owner, frame.number, path, target,
                       {}, frame.caller, {}, false, frame.lanes});
    return effects.back();
  }
  Literal fresh() { return {atoms++, true}; }
  Literal project(Literal base, unsigned owner, Value source, Lanes lanes);
  Literal atStart(unsigned owner, Operation *var, Value read, Lanes lanes) {
    auto [it, inserted] = initial.try_emplace({owner, var}, atoms);
    if (inserted) {
      result.sources.try_emplace(atoms, owner, read);
      ++atoms;
    }
    return project({it->second, true}, owner, read, lanes);
  }
  void setVersion(Key key, ReachingWrite version) {
    if (branchEntry)
      branchEntry->try_emplace(key, versions.lookup(key));
    versions[key] = version;
  }
  Literal literal(Frame &frame, Value value);
  Literal graphValue(unsigned owner, Value value, Lanes lanes = {});
  LogicalResult access(Frame &frame, Operation *op, Path path);
  LogicalResult call(Frame &frame, CallOp call, Path path, unsigned depth,
                     bool inLoop);
  LogicalResult visit(Frame &frame, ArrayRef<Operation *> ops, Path path,
                      unsigned depth, bool inLoop);
  LogicalResult indexWrites(unsigned index);
  LogicalResult checkWrites();
  LogicalResult indexResourceAccesses();
};

static Literal inverted(Literal value) { return {value.atom, !value.positive}; }

// Each projected predicate retains its source atom for pairwise physical
// comparisons. A parent's scalar can be shared by every lane, while the
// output of a static.get in the same parent can still be lane-varying.
Literal AnalysisSession::project(Literal base, unsigned owner, Value source, Lanes lanes) {
  auto &construction = definition(owner).construction;
  auto *op = source.getDefiningOp();
  if (hierarchy.lanes(owner) == 1 && (!construction || !op || !construction->domain(op))) {
    if (hierarchy.lanes(transaction().originOccurrence) > 1)
      result.projections.try_emplace(base.atom, TransactionAnalysis::ProjectedAtom{base.atom, {}});
    return base;
  }
  if (lanes.empty())
    return base;
  auto id = fresh();
  result.sources.try_emplace(id.atom, owner, source);
  result.projections.try_emplace(id.atom, TransactionAnalysis::ProjectedAtom{base.atom, lanes});
  return id;
}

// The graph is evaluated before its captured values enter a Rule. Borrow
// the identity of the parent's operand even for a forwarded data input.
Literal AnalysisSession::graphValue(unsigned owner, Value value, Lanes lanes) {
  bool negate = false;
  llvm::SmallPtrSet<Operation *, 4> seen;
  for (;;) {
    auto found = graphValues.find({owner, value});
    if (found != graphValues.end()) {
      auto id = project(found->second, owner, value, lanes);
      return negate ? inverted(id) : id;
    }
    if (auto op = value.getDefiningOp<ac::BitsUnaryOp>()) {
      // Forward references are legal in graphs. Dependency analysis diagnoses cycles.
      if (!seen.insert(op).second)
        break;
      value = op->getOperand(0);
      negate = !negate;
      continue;
    }
    if (auto read = value.getDefiningOp<ReadOp>()) {
      auto *var = SymbolTable::lookupSymbolIn(definition(owner).module, read.getStateAttr());
      if (var) {
        auto id = atStart(owner, var, value, lanes);
        return negate ? inverted(id) : id;
      }
    }
    auto arg = dyn_cast<BlockArgument>(value);
    auto &instance = hierarchy.occurrences[owner];
    if (!arg || !instance.parent)
      break;
    auto &parent = definition(*instance.parent);
    Value actual = parent.connections->input(instance.declaration, arg.getArgNumber());
    if (!actual)
      break;
    owner = *instance.parent;
    value = actual;
  }
  auto id = fresh();
  graphValues.try_emplace({owner, value}, id);
  result.sources.try_emplace(id.atom, owner, value);
  id = project(id, owner, value, lanes);
  return negate ? inverted(id) : id;
}

Literal AnalysisSession::literal(Frame &frame, Value value) {
  bool negate = false;
  while (auto op = value.getDefiningOp<ac::BitsUnaryOp>()) {
    value = op->getOperand(0);
    negate = !negate;
  }
  auto [it, inserted] = frame.values.try_emplace(value, Literal{atoms, true});
  if (inserted) {
    result.sources.try_emplace(atoms, frame.owner, value);
    ++atoms;
  }
  return negate ? inverted(it->second) : it->second;
}

static std::optional<uint64_t> fixedRow(Value index) {
  uint64_t row;
  if (auto constant = index.getDefiningOp<ac::BitsConstantOp>()) {
    auto number = ac::directBitsConstantInteger(constant.getValue());
    if (number && !number.getCanonicalValue().getAsInteger(10, row))
      return row;
  }
  if (auto constant = index.getDefiningOp<ac::BitsConstant4Op>())
    if (!constant.getPattern().getAsInteger(2, row))
      return row;
  return std::nullopt;
}

LogicalResult AnalysisSession::access(Frame &frame, Operation *op, Path path) {
  auto &plan = *definition(frame.owner).clocked;
  StateKey state{};
  Lanes lanes = frame.lanes;
  if (auto it = plan.stateAccesses.find(op); it != plan.stateAccesses.end())
    state = {frame.owner, plan.variables[it->second]};
  else if (auto it = plan.formalAccesses.find(op); it != plan.formalAccesses.end()) {
    auto actual = frame.formals.lookup(it->second);
    state = actual.state;
    lanes = actual.lanes;
  }
  if (!state.variable)
    return op->emitOpError("ordered access requires an actual state binding");
  bool writing = isa<WriteOp>(op);
  auto &effect = record(writing ? Kind::Write : Kind::Read, op, frame, path, state.variable);
  effect.ownerOccurrence = state.ownerOccurrence;
  effect.lanes = lanes;
  ++result.accesses;
  Key key{state.ownerOccurrence, state.variable};
  effect.previousWrite = versions.lookup(key);
  if (effect.previousWrite.kind == ReachingWrite::Single &&
      transaction().effects[effect.previousWrite.step].lanes != lanes)
    effect.previousWrite = {ReachingWrite::Merged};
  if (writing) {
    if (written.insert(key).second)
      transaction().writes.push_back(state);
    unsigned step = transaction().effects.size() - 1;
    setVersion(key, {ReachingWrite::Single, step});
    if (Value index = cast<WriteOp>(op).getIndex()) {
      auto binding = frame.values.find(index);
      if (binding != frame.values.end() && binding->second.positive) {
        auto source = result.sources.find(binding->second.atom);
        if (source != result.sources.end())
          index = source->second.second;
      }
      if (auto row = fixedRow(index))
        fixedRows.try_emplace(step, *row);
    }
  } else if (effect.previousWrite.kind == ReachingWrite::Initial &&
             !plan.formalAccesses.contains(op)) {
    auto initialValue = atStart(key.first, key.second, op->getResult(0), lanes);
    frame.values.try_emplace(op->getResult(0), initialValue);
  }
  return success();
}

LogicalResult AnalysisSession::call(Frame &frame, CallOp op, Path path,
                                    unsigned depth, bool inLoop) {
  auto &def = definition(frame.owner);
  auto &plan = *def.clocked;
  if (auto fifo = plan.fifoCalls.find(op); fifo != plan.fifoCalls.end()) {
    record(Kind::Queue, op, frame, path, plan.fifos[fifo->second.fifo].instance)
        .mayRepeat = inLoop;
    return success();
  }
  if (auto mem = plan.transactionMemoryCalls.find(op); mem != plan.transactionMemoryCalls.end()) {
    record(Kind::Memory, op, frame, path, plan.memories[mem->second.memory].instance)
        .mayRepeat = inLoop;
    return success();
  }
  Frame next;
  next.owner = frame.owner;
  next.lanes = frame.lanes;
  next.number = ++frames;
  auto resolved = program.methodBinding(plan, op);
  if (failed(resolved))
    return failure();
  MethodOp method = resolved->target;
  if (resolved->receiver) {
    const auto &binding = *resolved->receiver;
    if (!binding.path.empty() || binding.formal) {
      auto actual = hierarchy.receivers.find({frame.owner, op});
      if (actual == hierarchy.receivers.end())
        return op.emitOpError("no bound Method receiver");
      next.owner = actual->second;
      auto map = hierarchy.receiverLanes(frame.owner, op);
      if (frame.lanes.empty())
        next.lanes = map;
      else if (!map.empty()) {
        if (failed(budget.debit(frame.lanes.size(), op)))
          return failure();
        auto route = std::make_shared<std::vector<unsigned>>();
        route->reserve(frame.lanes.size());
        for (unsigned lane : frame.lanes)
          route->push_back(map[lane]);
        next.lanes = *route;
        result.composedLanes.push_back(std::move(route));
      }
    }
    for (const auto &formal : binding.formals) {
      unsigned owner = frame.owner;
      unsigned ordinal = formal.slot;
      if (!formal.local) {
        auto &route = def.childStates[formal.slot].route;
        for (auto step : route.path) {
          auto &children = hierarchy.occurrences[owner].children;
          auto target = llvm::find_if(children, [&](unsigned id) {
            return hierarchy.occurrences[id].declaration == step;
          });
          if (target == children.end())
            return op.emitOpError("missing actual writable owner");
          owner = *target;
        }
        ordinal = route.state;
      }
      next.formals[formal.formal] = {
          {owner, definition(owner).clocked->variables[ordinal]}, frame.lanes};
    }
  } else {
    for (auto [formal, actual] : resolved->forwarded) {
      auto state = frame.formals.find(actual);
      if (state == frame.formals.end())
        return op.emitOpError("missing forwarded writable state binding");
      next.formals[formal] = state->second;
    }
  }
  if (depth >= 128)
    return op.emitOpError("ordered Method call chain exceeds 128");
  auto &body = method.getBody().front();
  for (auto [arg, actual] : resolved->inputs)
    next.values.try_emplace(arg, literal(frame, actual));
  // A capture observes the receiver's graph, even when the caller has
  // already proposed a write to a state used by that graph.
  if (failed(budget.debit(method.getCaptures().size(), op)))
    return failure();
  for (auto [arg, value] : llvm::zip_equal(method.getCaptureArguments(),
                                           method.getCaptures()))
    next.values.try_emplace(arg, graphValue(next.owner, value, next.lanes));
  auto &effect = record(Kind::Call, op, frame, path, method);
  effect.ownerOccurrence = next.owner;
  effect.lanes = next.lanes;
  next.caller = transaction().effects.size() - 1;
  ++result.bindings;
  if (failed(visit(next, result.summaries[summary.lookup(method)].ordered,
                   path, depth + 1, inLoop)))
    return failure();
  for (auto [ret, source] : llvm::zip(op.getResults(), body.getTerminator()->getOperands()))
    frame.values.try_emplace(ret, literal(next, source));
  return success();
}

// Keep only the ordered operations in each summary. Pure computation is
// reachable through operands, and is neither cloned nor reevaluated here.
static SmallVector<Operation *> ordered(Block &body) {
  SmallVector<Operation *> ops;
  for (Operation &op : body)
    if (isa<CallOp, ReadOp, WriteOp, IfOp, LoopOp, GuardOp, EffectOp, YieldOp>(op))
      ops.push_back(&op);
  return ops;
}

LogicalResult AnalysisSession::visit(Frame &frame, ArrayRef<Operation *> ops,
                                     Path path, unsigned depth, bool inLoop) {
  for (Operation *op : ops) {
    if (failed(budget.debit(1 + op->getNumOperands(), op)))
      return failure();
    if (isa<ReadOp, WriteOp>(op)) {
      if (failed(access(frame, op, path)))
        return failure();
    } else if (auto invoke = dyn_cast<CallOp>(op)) {
      if (failed(call(frame, invoke, path, depth, inLoop)))
        return failure();
    } else if (auto guard = dyn_cast<GuardOp>(op)) {
      auto predicate = literal(frame, guard.getPredicate());
      auto &effect = record(Kind::Guard, op, frame, path);
      effect.predicate = predicate;
      effect.mayRepeat = inLoop;
      // A conditional guard cannot be required on an untaken path.
      if (path == analysis::Conditions::always && !inLoop) {
        auto &required = transaction().required;
        required = result.conditions.require(required, predicate);
      }
    } else if (auto branch = dyn_cast<IfOp>(op)) {
      auto condition = literal(frame, branch.getPredicate());
      record(Kind::Branch, op, frame, path).predicate = condition;
      Versions entry;
      for (Region &arm : op->getRegions()) {
        // An iteration-local value cannot establish cross-iteration
        // exclusion. Retain the branch site but do not assume its polarity.
        Path armPath = inLoop ? path : result.conditions.require(path, condition);
        if (!arm.empty()) {
          Versions *parent = branchEntry;
          branchEntry = &entry;
          auto status = visit(frame, ordered(arm.front()), armPath, depth, inLoop);
          branchEntry = parent;
          if (failed(status))
            return failure();
        }
        for (const auto &[key, version] : entry)
          versions[key] = version;
        condition = inverted(condition);
      }
      // A write is a distinct effect step on exactly one arm. Any touched
      // key therefore has no single reaching step at this join. Untouched
      // keys retain the incoming version, including an earlier unique write.
      for (const auto &change : entry)
        setVersion(change.first, {ReachingWrite::Merged});
    } else if (auto loop = dyn_cast<LoopOp>(op)) {
      record(Kind::Loop, op, frame, path);
      // One visit represents all iterations. Only a single-trip loop
      // preserves the identity of an iteration-local control predicate.
      auto count = loop.getTripCountAttr().getValue().getZExtValue();
      if (count && failed(visit(frame, ordered(loop.getBody().front()), path, depth,
                                inLoop || count > 1)))
        return failure();
    } else if (auto effect = dyn_cast<EffectOp>(op)) {
      if (effect.getKind() == "report") {
        auto name = effect.getSpecAttr().getAs<StringAttr>("name");
        auto &names = reports[{frame.owner, effect.getLogicalOwnerAttr()}];
        if (inLoop || !names.insert(name).second)
          return effect.emitOpError("report name must be unique within logical owner: ")
                 << name.getValue();
      }
      if (effect.getKind() == "assert" && program.namedClockDomains)
        return effect.emitOpError("assertions require a generated-default-domain root");
      record(Kind::Observe, op, frame, path);
    } else if (isa<YieldOp>(op) && isa<MethodOp, RuleOp>(op->getParentOp())) {
      record(Kind::Return, op, frame, path);
    }
  }
  return success();
}

static std::string named(const StructuredHierarchy &hierarchy, unsigned occurrence,
                         Operation *op) {
  return hierarchy.describe("root", occurrence) + "." +
         SymbolTable::getSymbolName(op).str();
}

static std::string describe(const WriteRegion &region) {
  std::string text;
  llvm::raw_string_ostream os(text);
  auto append = [&](ArrayAttr fields) {
    if (fields)
      for (Attribute field : fields)
        os << "." << cast<StringAttr>(field).getValue();
  };
  append(region.fields);
  if (region.indexed) {
    os << "[";
    if (region.row)
      os << *region.row;
    else
      os << "?";
    os << "]";
    append(region.rowFields);
  }
  return text.empty() ? "<whole>" : text;
}

LogicalResult AnalysisSession::indexWrites(unsigned index) {
  auto &tx = transaction();
  auto &conditions = result.conditions;
  for (auto [offset, effect] : llvm::enumerate(tx.effects)) {
    if (effect.kind != Kind::Write)
      continue;
    Key key{effect.ownerOccurrence, effect.target};
    auto [found, first] = result.states.try_emplace(key);
    if (first)
      stateOrder.push_back(key);
    auto &state = found->second;
    auto write = cast<WriteOp>(effect.site);
    WriteRegion region{write.getFieldsAttr(), bool(write.getIndex()), std::nullopt,
                       write.getRowFieldsAttr()};
    if (auto row = fixedRows.find(offset); row != fixedRows.end())
      region.row = row->second;
    Path effective = tx.required;
    if (failed(budget.debit(conditions.term(effect.path).length, effect.site)))
      return failure();
    for (Path id = effect.path; id; id = conditions.term(id).parent)
      effective = conditions.require(effective, conditions.term(id).literal);
    if (state.writers.empty() || state.writers.back() != index)
      state.writers.push_back(index);
    state.writes.push_back({index, static_cast<unsigned>(offset), effective, region});
  }
  return success();
}

LogicalResult AnalysisSession::checkWrites() {
  for (Key key : stateOrder) {
    auto &state = result.states.at(key);
    SmallVector<PhysicalDriver, 2> sites;
    for (auto &write : state.writes)
      sites.push_back({write.transaction, write.effect, write.condition, &write.region});
    auto conflict = [&](DriverConflict pair) {
      const auto &prior = state.writes[pair.first];
      const auto &current = state.writes[pair.second];
      const auto &region = current.region;
      const auto &tx = result.transactions[current.transaction];
      const auto &effect = tx.effects[current.effect];
      const auto &other = result.transactions[prior.transaction];
      auto problem = effect.site->emitOpError("conflicting writes to ");
      problem << named(hierarchy, effect.ownerOccurrence, effect.target) << " by "
          << named(hierarchy, other.originOccurrence, other.rule) << " and "
          << named(hierarchy, tx.originOccurrence, tx.rule)
          << " (cannot prove mutually exclusive write conditions)";
      pair.describe(problem);
      if (region.indexed || prior.region.indexed || region.fields || prior.region.fields)
        problem << " overlapping regions " << describe(prior.region)
                << " and " << describe(region);
      problem.attachNote(other.effects[prior.effect].site->getLoc()) << "other write here";
      problem.attachNote(other.rule->getLoc()) << "first transaction starts here";
      problem.attachNote(tx.rule->getLoc()) << "second transaction starts here";
      auto trace = [&](const BoundTransaction &source, unsigned step) {
        while (auto parent = source.effects[step].caller) {
          const auto &call = source.effects[*parent];
          problem.attachNote(call.site->getLoc())
              << "through " << named(hierarchy, call.ownerOccurrence, call.target);
          step = *parent;
        }
      };
      trace(other, prior.effect);
      trace(tx, current.effect);
      return failure();
    };
    if (failed(checkDrivers(hierarchy, result, budget, sites, state.writerCapacity,
                            result.comparisons, conflict)))
      return failure();
  }
  return success();
}

LogicalResult AnalysisSession::indexResourceAccesses() {
  if (result.resources.empty())
    return success();
  budget.setPhase("binding resource conditions");
  auto &conditions = result.conditions;
  for (auto [index, tx] : llvm::enumerate(result.transactions)) {
    // A guard in an arm can only constrain accesses whose path implies
    // that arm. Include guards reached after the access in a nested Method.
    llvm::DenseMap<Path, SmallVector<Literal, 1>> guards;
    for (auto &item : tx.effects)
      if (item.kind == Kind::Guard && item.path && !item.mayRepeat)
        guards[item.path].push_back(*item.predicate);
    for (auto [step, item] : llvm::enumerate(tx.effects)) {
      if (item.kind != Kind::Queue && item.kind != Kind::Memory)
        continue;
      if (failed(budget.debit(1 + conditions.term(item.path).length, item.site)))
        return failure();
      Path effective = tx.required;
      for (Path id = item.path; id; id = conditions.term(id).parent) {
        effective = conditions.require(effective, conditions.term(id).literal);
        if (auto found = guards.find(id); found != guards.end()) {
          if (failed(budget.debit(found->second.size(), item.site)))
            return failure();
          for (auto literal : found->second)
            effective = conditions.require(effective, literal);
        }
      }
      result.resourceAccesses.push_back({unsigned(index), unsigned(step), effective});
    }
  }
  return success();
}

LogicalResult AnalysisSession::run() {
  budget.setPhase("binding hierarchy transactions");
  for (auto &def : program.definitions)
    for (Operation &op : def.module.getBody().front())
      if (isa<MethodOp, RuleOp>(op)) {
        auto ops = ordered(op.getRegion(0).front());
        summary.try_emplace(&op, result.summaries.size());
        result.summaries.push_back({&op, {ops.begin(), ops.end()}});
      }
  for (unsigned owner = 0; owner < hierarchy.occurrences.size(); ++owner) {
    auto &plan = definition(owner).clocked;
    if (!plan)
      continue;
    for (auto &fifo : plan->fifos)
      result.resources.push_back({owner, fifo.instance});
    for (auto &mem : plan->memories)
      result.resources.push_back({owner, mem.instance});
    for (auto &entry : plan->rules) {
      auto rule = entry.operation;
      unsigned index = result.transactions.size();
      result.transactions.push_back({owner, rule, {}, {}});
      versions.clear();
      fixedRows.clear();
      written.clear();
      Frame root;
      root.owner = owner;
      root.number = ++frames;
      for (auto [arg, actual] : llvm::zip(rule.getBody().front().getArguments(),
                                          rule.getCaptures()))
        root.values.try_emplace(arg, graphValue(owner, actual));
      auto &ops = result.summaries[summary.lookup(rule)].ordered;
      if (failed(visit(root, ops, analysis::Conditions::always, 0, false)))
        return failure();
      if (failed(indexWrites(index)))
        return failure();
    }
  }
  budget.setPhase("proving hierarchy writes");
  if (failed(checkWrites()) || failed(indexResourceAccesses()))
    return failure();
  program.transactions.emplace(std::move(result));
  return success();
}
} // namespace

LogicalResult analyzeTransactions(StructuredProgram &program, Budget &budget) {
  return AnalysisSession(program, budget).run();
}

} // namespace acir::gfir
