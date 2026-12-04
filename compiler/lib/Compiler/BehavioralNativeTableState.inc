// SPDX-License-Identifier: BSD-3-Clause

// The ordinary four-state Rule owns uncommon values. Only whole-state
// proposals from a pure, total transition can use a second representation.
static constexpr llvm::StringLiteral nativeTableSupport = R"cpp(
#include <variant>
namespace pyc_behavior {
template <class UInt, unsigned Low, unsigned Width, std::size_t Count, bool IsTable>
struct NativeField {
  using Type = std::conditional_t<IsTable, std::array<UInt, Count>, UInt>;
  template <unsigned N> static void decode(Type &dst, const Bits<N> &image) noexcept {
    if constexpr (IsTable) {
      for (std::size_t i = 0; i < Count; ++i)
        dst[i] = sliceWords<Width>(image, Low + (Count - 1 - i) * Width).value();
    } else {
      dst = sliceWords<Width>(image, Low).value();
    }
  }
  template <unsigned N> static void encode(Bits<N> &image, const Type &src) noexcept {
    if constexpr (IsTable) {
      for (std::size_t i = 0; i < Count; ++i)
        writeKnownBits<Width>(image, Low + (Count - 1 - i) * Width, src[i]);
    } else {
      writeKnownBits<Width>(image, Low, src);
    }
  }
};

template <class Wire, class... Field> class NativeTableState {
public:
  using Native = std::tuple<typename Field::Type...>;
  const Native *known() const noexcept { return std::get_if<Native>(&slots_[current_]); }
  Wire value() const noexcept {
    if (auto *native = known()) {
      Bits<Wire::width> image;
      encode(image, *native, std::index_sequence_for<Field...>{});
      return unpack<Wire>(FourState<Wire::width>::known(image));
    }
    return std::get<Wire>(slots_[current_]);
  }
  template <unsigned Index, unsigned Width, unsigned Low>
  auto scalar() const noexcept {
    if (auto *native = known())
      return FourState<Width>::known(Bits<Width>{std::get<Index>(*native)});
    return slice<Width>(pack(std::get<Wire>(slots_[current_])), Low);
  }
  template <unsigned FieldIndex, unsigned Width, std::size_t Count, unsigned Low, unsigned KeyWidth>
  FourState<Width> row(const wire<Bits<KeyWidth>> &key) const noexcept {
    if (!isOne(Level::fromPacked(inRange<Count>(key)))) return FourState<Width>::unknown();
    const auto index = key.value().value();
    if (auto *native = known())
      return FourState<Width>::known(Bits<Width>{std::get<FieldIndex>(*native)[index]});
    return slice<Width>(pack(std::get<Wire>(slots_[current_])), Low+(Count-1-index)*Width);
  }
  void prepareKnown(const Native &value) {
    slots_[!current_] = value;
    scheduled_ = true;
  }
  void prepare(const Level &enabled, const std::optional<Wire> &proposed) {
    if (!enabled.isFullyKnown())
      throw gfsim::FourStateViolation("dffe enable must be known at posedge");
    if (isOne(enabled) && proposed) reset(*proposed);
    else hold();
  }
  void reset(const Wire &initial) {
    slots_[!current_] = initial;
    scheduled_ = true;
  }
  void hold() noexcept { scheduled_ = false; }
  void commit() noexcept {
    if (!scheduled_) return;
    current_ = !current_;
    scheduled_ = false;
    if (auto *wire = std::get_if<Wire>(&slots_[current_])) {
      const auto &bits = pack(*wire);
      if (bits.isFullyKnown()) {
        Native converted;
        decode(converted, bits.value(), std::index_sequence_for<Field...>{});
        slots_[current_] = std::move(converted);
      }
    }
  }
private:
  template <std::size_t... I> static void encode(Bits<Wire::width> &bits,
      const Native &n, std::index_sequence<I...>) noexcept {
    (Field::encode(bits, std::get<I>(n)), ...);
  }
  template <std::size_t... I> static void decode(Native &n, const Bits<Wire::width> &bits,
      std::index_sequence<I...>) noexcept {
    (Field::decode(std::get<I>(n), bits), ...);
  }
  std::array<std::variant<Wire, Native>, 2> slots_;
  bool current_ = false, scheduled_ = false;
};
} // namespace pyc_behavior
)cpp";

void BehavioralEmitter::planNativeTables() {
  for (const auto &definition : program.definitions)
    if (auto plan = nativeTablePlan(definition))
      nativeTables.try_emplace(definition.module, std::move(*plan));
}

std::optional<BehavioralEmitter::NativeTablePlan> BehavioralEmitter::nativeTablePlan(
    const gfir::StructuredDefinition &definition) {
  auto module = definition.module;
  if (!definition.clocked || definition.explicitDomains || definition.hasChecks() ||
      !definition.childStates.empty() || !definition.incomingStates.empty() ||
      !definition.inputAvailability.empty() || !definition.outputAvailability.empty() ||
      llvm::any_of(definition.fieldOutputs, [](const auto &f) { return !f.sources.empty(); }) ||
      !module.getBody().front().getOps<gfir::InstanceOp>().empty() ||
      wholeInput(definition) ||
      !wholeOutputs[&definition - program.definitions.data()].empty() ||
      llvm::any_of(definition.outputs, [](const auto &o) { return o.requiresPreparation; }))
    return std::nullopt;
  const auto &clocked = *definition.clocked;
  if (clocked.variables.size() != 1 || clocked.rules.size() != 1 ||
      !clocked.boundVariables.empty() || !clocked.methods.empty() ||
      !clocked.fifos.empty() || !clocked.memories.empty() || recordLayout(definition, 0))
    return std::nullopt;
  const auto &rule = clocked.rules.front();
  if (rule.sampled || !rule.resultUses.empty() || !rule.requirements.empty() ||
      !rule.guardCaptures.empty() || !rule.observations.empty() || !rule.checks.empty() ||
      rule.writes.size() != 1 || rule.writes[0] != 0)
    return std::nullopt;

  auto variable = clocked.variables[0];
  auto stateType = variable.getInitial().getType();
  if (!isa<ac::StructType>(stateType)) return std::nullopt;
  auto leaves = analysis.getLeaves(stateType, {}, variable);
  auto wireType = typedWire(stateType, variable);
  if (failed(leaves) || failed(wireType)) return std::nullopt;
  NativeTablePlan plan;
  llvm::DenseMap<llvm::StringRef, unsigned> fieldIndex;
  SmallVector<std::string> fields;
  bool hasTable = false;
  for (auto [index, leaf] : llvm::enumerate(*leaves)) {
    if (leaf.path.size() > 1) return std::nullopt;
    if (!leaf.path.empty()) fieldIndex.try_emplace(leaf.path.front().getValue(), index);
    auto table = dyn_cast<ac::TableType>(leaf.type);
    auto elem = table ? table.getElementType() : leaf.type;
    auto width = analysis.getPackedWidth(elem, {}, variable);
    if (!isa<ac::BitsType>(elem) || failed(width) || !*width || *width > 64 ||
        (table && table.getShape().size() != 1))
      return std::nullopt;
    hasTable |= bool(table);
    plan.stateFields.try_emplace(leaf.low, index);
    fields.push_back("pyc_behavior::NativeField<" + nativeInteger(*width).str() + ", " +
        std::to_string(leaf.low) + ", " + std::to_string(*width) + ", " +
        std::to_string(leaf.width / *width) + ", " + (table ? "true>" : "false>"));
  }
  if (!hasTable) return std::nullopt;
  plan.declaration = "  pyc_behavior::NativeTableState<" + *wireType + ", " +
                     join(fields, ", ") + "> " + stateName(0) + ";\n";

  // The source Rule must only choose a proposed whole value or the committed
  // one. More involved transactions retain their existing candidate frames.
  auto op = rule.operation;
  auto &body = op.getBody().front();
  auto writes = body.getOps<gfir::WriteOp>();
  if (!llvm::hasSingleElement(writes)) return std::nullopt;
  auto write = *writes.begin();
  if (write.getIndex() || clocked.writePaths.contains(write) ||
      llvm::any_of(body, [](Operation &o) {
        return !isa<gfir::ReadOp, gfir::IfOp, gfir::WriteOp, gfir::YieldOp>(o);
      }))
    return std::nullopt;
  auto source = [&](Value v) -> Value {
    if (auto arg = dyn_cast<BlockArgument>(v); arg && arg.getOwner() == &body)
      return op.getCaptures()[arg.getArgNumber()];
    return {};
  };
  Value next = source(write.getValue()), enabled;
  bool reversed = false;
  if (auto branch = write.getValue().getDefiningOp<gfir::IfOp>()) {
    if (branch->getNumResults() != 1 || !llvm::hasSingleElement(branch.getThenBody().front()) ||
        !llvm::hasSingleElement(branch.getElseBody().front())) return std::nullopt;
    auto arm = [](Region &region) { return cast<gfir::YieldOp>(region.front().back()).getValues()[0]; };
    Value a = arm(branch.getThenBody()), b = arm(branch.getElseBody());
    if (a.getDefiningOp<gfir::ReadOp>()) { std::swap(a,b); reversed = true; }
    if (!b.getDefiningOp<gfir::ReadOp>()) return std::nullopt;
    next = source(a);
    enabled = source(branch.getPredicate());
    if (!enabled) return std::nullopt;
  }
  if (!next || next.getType() != stateType) return std::nullopt;
  for (Operation &o : body)
    if (isa<gfir::IfOp>(o) && &o != write.getValue().getDefiningOp())
      return std::nullopt;

  llvm::DenseMap<Value, std::string> names;
  unsigned temp = 0;
  auto newName = [&] { return "pyc_n" + std::to_string(temp++); };
  std::string code;
  llvm::raw_string_ostream os(code);
  auto emit = [&](auto &&self, Value value, unsigned depth) -> std::string {
    // Deep graphs can use the regular iterative evaluator.
    if (depth > 512) return {};
    if (auto found = names.find(value); found != names.end()) return found->second;
    auto type = value.getType();
    std::string expr;
    if (auto arg = dyn_cast<BlockArgument>(value)) {
      if (arg.getOwner() != &module.getBody().front() || !isa<ac::BitsType>(type))
        return {};
      const auto &ids = definition.valueWires.find(value)->second;
      if (ids.size() != 1 || definition.wires[ids[0]].width > 64 ||
          !llvm::is_contained(definition.preparationInputs, ids[0])) return {};
      auto port = wireName(ids[0]);
      os << "      if (!" << port << ".isFullyKnown()) return false;\n";
      expr = port + ".value().value()";
    } else {
      Operation *node = value.getDefiningOp();
      if (isa<gfir::ReadOp>(node)) {
        if (value.getType() != stateType || node->hasAttr("fields")) return {};
        expr = "*pyc_current";
      } else {
        SmallVector<std::string> args;
        for (Value operand : node->getOperands()) {
          auto arg = self(self, operand, depth + 1);
          if (arg.empty()) return {};
          args.push_back(std::move(arg));
        }
        if (isNativeScalar(*node, true)) {
          auto width = analysis.getPackedWidth(type, {}, node);
          if (failed(width)) return {};
          // The native scalar operators use unsigned 64-bit intermediate values.
          for (auto &arg : args) arg = "std::uint64_t(" + arg + ")";
          auto scalar = nativeScalarExpression(*node, *width, args);
          if (failed(scalar)) return {};
          expr = "pyc_behavior::limitBits<" + std::to_string(*width) + ">(" + *scalar + ")";
        } else if (auto get = dyn_cast<ac::StructGetOp>(node)) {
          auto it = fieldIndex.find(get.getField());
          if (get.getValue().getType() != stateType || it == fieldIndex.end()) return {};
          expr = "std::get<" + std::to_string(it->second) + ">(" + args[0] + ")";
        } else if (isa<ac::StructCreateOp>(node) && type == stateType) {
          expr = "decltype(pyc_state_0)::Native{" + join(args, ", ") + "}";
        } else if (auto get = dyn_cast<ac::TableGetOp>(node)) {
          auto table = get.getInput().getType();
          auto size = analysis.getTableSize(table, {}, node);
          if (failed(size)) return {};
          auto range = args[1] + " < " + std::to_string(*size);
          if (cast<OpResult>(value).getResultNumber()) expr = "(" + range + ")";
          else {
            os << "      if (!(" << range << ")) return false;\n";
            expr = args[0] + "[" + args[1] + "]";
          }
        } else if (auto rotation = dyn_cast<ac::TableViewOp>(node)) {
          auto offset = analysis.getViewSourceOrdinal(rotation, 0, {});
          if (failed(offset)) return {};
          expr = "[&] { std::decay_t<decltype(" + args[0] + ")> rows; std::rotate_copy(" +
                 args[0] + ".begin(), " + args[0] + ".begin() + " + std::to_string(*offset) +
                 ", " + args[0] + ".end(), rows.begin()); return rows; }()";
        } else if (auto map = dyn_cast<ac::TableMapOp>(node)) {
          auto t = cast<ac::TableType>(type);
          auto size = analysis.getTableSize(t, {}, map);
          auto width = analysis.getPackedWidth(t.getElementType(), {}, map);
          if (map->getNumResults() != 1 || !isa<ac::BitsType>(t.getElementType()) ||
              t.getShape().size() != 1 ||
              failed(size) || failed(width) || *width > 64) return {};
          auto a = newName(), i = newName();
          os << "      std::array<" << nativeInteger(*width) << ", " << *size << "> " << a
             << ";\n      for (std::size_t " << i << " = 0; " << i << " < " << *size
             << "; ++" << i << ") {\n";
          auto &row = map.getBody().front();
          names[row.getArgument(0)] = i;
          for (unsigned n = 0; n < args.size(); ++n)
            names[row.getArgument(n + 1)] = args[n] + (n < map.getTables().size() ? "["+i+"]" : "");
          auto y = cast<ac::YieldOp>(row.back()).getValues()[cast<OpResult>(value).getResultNumber()];
          auto yExpr = self(self, y, depth + 1);
          if (yExpr.empty()) return {};
          os << "        " << a << "[" << i << "] = " << yExpr << ";\n      }\n";
          names[value] = a;
          return a;
        } else {
          return {};
        }
      }
    }
    auto name = newName();
    os << "      const auto " << (isa<ac::BitsType>(type) ? "" : "&") << name << " = " << expr << ";\n";
    names[value] = name;
    return name;
  };
  // A direct input guard can hold unknown committed data without importing it.
  // Other predicates may reference a projected field of the native state.
  bool inputGuard = enabled && isa<BlockArgument>(enabled);
  auto bindCurrent = [&] {
    os << "      const auto *pyc_current = pyc_state_0.known();\n"
          "      if (!pyc_current) return false;\n";
  };
  if (!inputGuard) bindCurrent();
  if (enabled) {
    auto guard = emit(emit, enabled, 0);
    if (guard.empty()) return std::nullopt;
    os << "      if (" << (reversed ? "" : "!") << guard << ") { pyc_state_0.hold(); return true; }\n";
  }
  if (inputGuard) bindCurrent();
  auto proposed = emit(emit, next, 0);
  if (proposed.empty()) return std::nullopt;
  os << "      pyc_state_0.prepareKnown(" << proposed << ");\n      return true;\n";
  plan.preparation =
      "    if (!pyc_active) {\n      pyc_domain.prepare(pyc_sample);\n"
      "      if (pyc_sample.rising && pyc_sample.resetActive) pyc_reset_state();\n      return;\n    }\n"
      "    if ([&]() {\n" + os.str() + "    }()) { pyc_domain.prepare(pyc_sample); return; }\n";
  return plan;
}
