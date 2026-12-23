#include "../Dialect/ACIR/ACIRSourceContracts.h"
#include "../Dialect/ACIR/HardwareSourceChecks.h"
#include "FinalCppNames.h"
#include "HardwareEmitCommon.h"
#include "mlir/IR/Builders.h"
#include "pycircuit/Dialect/ACIR/HardwareDomains.h"
#include "llvm/ADT/APSInt.h"
#include "llvm/ADT/DenseSet.h"
#include "llvm/ADT/ScopeExit.h"
#include "llvm/ADT/SetVector.h"
#include "llvm/ADT/SmallString.h"
#include "llvm/ADT/StringSet.h"
#include "llvm/ADT/StringSwitch.h"
#include "llvm/Support/JSON.h"
#include "llvm/Support/Path.h"
#include <algorithm>
#include <array>
#include <cassert>
#include <cstdlib>
#include <functional>
#include <limits>
#include <tuple>
using namespace mlir;
namespace acir::compiler {
StringRef cppSystemClockSupport() {
  return R"cpp(
class pyc_system_sampled_clock {
public:
  void prepare(const gfsim::wire<gfsim::Bits<1>> &clock,
               const gfsim::wire<gfsim::Bits<1>> &reset,
               gfsim::ResetSemantics semantics) {
    const auto sample = gfsim::evaluateSampledClock(clock_, clock, reset, semantics);
    if (sample.fault == gfsim::SampledClockFault::UnknownClock)
      throw gfsim::FourStateViolation("System clock must be known");
    if (sample.fault == gfsim::SampledClockFault::UnknownReset)
      throw gfsim::FourStateViolation("System reset must be known at posedge");
    nextClock_ = sample.nextClock;
  }
  void reset() noexcept { nextClock_ = false; }
  void discard() noexcept { nextClock_ = clock_; }
  void commit() noexcept { clock_ = nextClock_; }

private:
  bool clock_ = false;
  bool nextClock_ = false;
};
)cpp";
}

std::string jsonString(StringRef value) {
  std::string text;
  llvm::raw_string_ostream out(text);
  out << llvm::json::Value(value);
  return text;
}
std::string displayLiteral(StringRef value) {
  std::string text;
  text.reserve(value.size());
  for (char character : value) {
    switch (character) {
    case '\\':
      text += "\\\\";
      break;
    case '"':
      text += "\\\"";
      break;
    case '\n':
      text += "\\n";
      break;
    case '\r':
      text += "\\r";
      break;
    case '\t':
      text += "\\t";
      break;
    case '%':
      text += "%%";
      break;
    default:
      text += character;
      break;
    }
  }
  return text;
}
namespace {
FailureOr<std::string> identifier(StringRef raw, Operation *site) {
  auto value = legalizeIdentifier(raw, [&] { return site->emitOpError(); });
  if (failed(value))
    return failure();
  return *value;
}
FailureOr<std::string> qualified(StringRef raw, Operation *site,
                                 StringRef separator) {
  SmallVector<StringRef> parts;
  raw.split(parts, '.', -1, true);
  std::string output;
  for (auto part : parts) {
    if (part.empty())
      return site->emitOpError() << "empty hardware symbol component";
    auto item = identifier(part, site);
    if (failed(item))
      return failure();
    if (!output.empty())
      output += separator.str();
    output += *item;
  }
  return output;
}
bool closedStatic(Attribute attribute, const ac::HardwareBindings &bindings,
                  const HardwareEmitContext *context = nullptr,
                  Operation *site = nullptr) {
  if (auto expression = dyn_cast_or_null<ac::StaticExprAttr>(attribute))
    return closedStatic(expression.getTree(), bindings, context, site);
  if (auto dictionary = dyn_cast_or_null<DictionaryAttr>(attribute)) {
    auto kind = dictionary.getAs<StringAttr>("kind");
    if (context && kind && kind.getValue() == "select") {
      auto condition = dictionary.getAs<ac::StaticExprAttr>("condition");
      if (closedStatic(condition, bindings, context, site)) {
        auto value =
            context->analysis.evaluateStatic(condition, bindings, site);
        if (succeeded(value))
          if (auto boolean = dyn_cast<BoolAttr>(*value))
            return closedStatic(dictionary.getAs<ac::StaticExprAttr>(
                                    boolean.getValue() ? "yes" : "no"),
                                bindings, context, site);
      }
    }
    if (context && kind && kind.getValue() == "binary") {
      auto opcode = dictionary.getAs<StringAttr>("operator");
      if (opcode &&
          (opcode.getValue() == "and_bool" || opcode.getValue() == "or_bool")) {
        auto lhs = dictionary.getAs<ac::StaticExprAttr>("lhs");
        if (closedStatic(lhs, bindings, context, site)) {
          auto value = context->analysis.evaluateStatic(lhs, bindings, site);
          if (succeeded(value))
            if (auto boolean = dyn_cast<BoolAttr>(*value))
              if ((opcode.getValue() == "and_bool" && !boolean.getValue()) ||
                  (opcode.getValue() == "or_bool" && boolean.getValue()))
                return true;
        }
      }
    }
    if (kind && kind.getValue() == "reference") {
      auto ref = dictionary.getAs<DictionaryAttr>("ref");
      if (!bindings.owner || !ref || !ref.getAs<FlatSymbolRefAttr>("owner") ||
          ref.getAs<FlatSymbolRefAttr>("owner").getValue() !=
              SymbolTable::getSymbolName(bindings.owner).getValue())
        return false;
      auto name = ref.getAs<StringAttr>("name");
      auto found = name ? bindings.integers.find(name.getValue())
                        : bindings.integers.end();
      return found != bindings.integers.end() &&
             closedStatic(found->second, {}, context, site);
    }
    if (kind && kind.getValue() == "type_width") {
      auto type = dictionary.getAs<TypeAttr>("type");
      if (!type)
        return false;
      Type value = type.getValue();
      if (auto formal = dyn_cast<ac::TypeParamType>(value)) {
        if (!bindings.owner ||
            formal.getOwner().getValue() !=
                SymbolTable::getSymbolName(bindings.owner).getValue())
          return false;
        auto found = bindings.types.find(formal.getName().getValue());
        if (found == bindings.types.end() ||
            isa<ac::TypeParamType>(found->second))
          return false;
        value = found->second;
      }
      if (auto bits = dyn_cast<ac::BitsType>(value))
        return closedStatic(bits.getWidth(), bindings, context, site);
      return isa<ac::StructType, ac::EnumType>(value);
    }
    for (auto field : dictionary)
      if (!closedStatic(field.getValue(), bindings, context, site))
        return false;
  }
  if (auto array = dyn_cast_or_null<ArrayAttr>(attribute))
    for (auto item : array)
      if (!closedStatic(item, bindings, context, site))
        return false;
  return true;
}
StringRef arithmeticHelper(const HardwareEmitContext &context, StringRef opcode,
                           bool rtl) {
  bool floorDiv = opcode == "floordiv";
  if (!rtl)
    return floorDiv ? "pyc_floordiv" : "pyc_mod";
  if (auto *package = context.rtlPackage)
    (floorDiv ? package->floorDiv : package->mod) = true;
  return floorDiv ? "pycircuit_types::pyc_floordiv" : "pycircuit_types::pyc_mod";
}
// True when this node renders as a signed arithmetic helper call, whose result
// is already `logic signed [63:0]`.
bool arithmeticCall(DictionaryAttr tree) {
  auto kind = tree ? tree.getAs<StringAttr>("kind") : StringAttr();
  if (!kind || kind.getValue() != "binary")
    return false;
  auto opcode = tree.getAs<StringAttr>("operator");
  return opcode && (opcode.getValue() == "floordiv" ||
                    opcode.getValue() == "mod");
}
FailureOr<std::string>
staticTree(HardwareEmitContext const &context, DictionaryAttr tree,
           Operation *site, bool rtl,
           const ac::HardwareBindings *bindings = nullptr) {
  auto kind = tree.getAs<StringAttr>("kind");
  if (!kind)
    return site->emitOpError() << "static expression has no kind";
  StringRef tag = kind.getValue();
  ac::HardwareBindings empty;
  auto &scope = bindings ? *bindings : empty;
  if (closedStatic(tree, scope, &context, site)) {
    auto value = context.analysis.evaluateStatic(
        ac::StaticExprAttr::get(tree.getContext(), tree), scope, site);
    if (failed(value))
      return failure();
    if (auto integer = dyn_cast<ac::MathIntAttr>(*value))
      return integer.getCanonicalValue().str();
    if (auto boolean = dyn_cast<BoolAttr>(*value))
      return std::string(boolean.getValue() ? "1" : "0");
  }

  if (tag == "literal") {
    auto data = tree.getAs<DictionaryAttr>("value");
    auto value = data ? data.get("value") : Attribute();
    if (auto integer = dyn_cast_or_null<ac::MathIntAttr>(value))
      return integer.getCanonicalValue().str();
    if (auto boolean = dyn_cast_or_null<BoolAttr>(value))
      return std::string(boolean.getValue() ? "1" : "0");
    return site->emitOpError() << "unsupported static literal";
  }
  if (tag == "reference") {
    auto ref = tree.getAs<DictionaryAttr>("ref");
    auto name = ref ? ref.getAs<StringAttr>("name") : StringAttr();
    if (!name)
      return site->emitOpError() << "static reference has no name";
    if (bindings && bindings->owner && ref.getAs<FlatSymbolRefAttr>("owner") &&
        ref.getAs<FlatSymbolRefAttr>("owner").getValue() ==
            SymbolTable::getSymbolName(bindings->owner).getValue()) {
      auto found = bindings->integers.find(name.getValue());
      if (found != bindings->integers.end()) {
        if (auto integer = dyn_cast<ac::MathIntAttr>(found->second))
          return integer.getCanonicalValue().str();
        if (auto expression = dyn_cast<ac::StaticExprAttr>(found->second))
          return staticTree(context, expression.getTree(), site, rtl, bindings);
      }
    }
    return rtl ? context.rtlFormalName(name.getValue(), site)
               : context.cppFormalName(name.getValue(), site);
  }
  if (tag == "type_width") {
    auto type = tree.getAs<TypeAttr>("type");
    if (!type)
      return site->emitOpError() << "type_width has no type";
    auto payload = type.getValue();
    if (bindings) {
      auto resolved = context.analysis.resolveType(payload, *bindings, site);
      if (failed(resolved))
        return failure();
      payload = *resolved;
    }
    auto rendered = rtl ? context.rtlType(payload, site)
                        : (bindings ? context.cppType(payload, *bindings, site)
                                    : context.cppType(payload, site));
    if (failed(rendered))
      return failure();
    return rtl ? ("$bits(" + *rendered + ")")
               : ("gfsim::hardware_traits<" + *rendered + ">::width");
  }
  if (tag == "select") {
    auto a = staticTree(context,
                        tree.getAs<ac::StaticExprAttr>("condition").getTree(),
                        site, rtl, bindings);
    auto b =
        staticTree(context, tree.getAs<ac::StaticExprAttr>("yes").getTree(),
                   site, rtl, bindings);
    auto c = staticTree(context, tree.getAs<ac::StaticExprAttr>("no").getTree(),
                        site, rtl, bindings);
    if (failed(a) || failed(b) || failed(c))
      return failure();
    return "((" + *a + ") ? (" + *b + ") : (" + *c + "))";
  }
  auto opcode = tree.getAs<StringAttr>("operator");
  if (!opcode)
    return site->emitOpError() << "static operator is absent";
  auto symbol = llvm::StringSwitch<StringRef>(opcode.getValue())
                    .Case("neg", "-")
                    .Case("invert", "~")
                    .Case("not", "!")
                    .Case("add", "+")
                    .Case("sub", "-")
                    .Case("mul", "*")
                    .Case("floordiv", "/")
                    .Case("mod", "%")
                    .Case("and_bits", "&")
                    .Case("or_bits", "|")
                    .Case("xor_bits", "^")
                    .Case("shl", "<<")
                    .Case("shr", ">>")
                    .Case("eq", "==")
                    .Case("ne", "!=")
                    .Case("lt", "<")
                    .Case("le", "<=")
                    .Case("gt", ">")
                    .Case("ge", ">=")
                    .Case("and_bool", "&&")
                    .Case("or_bool", "||")
                    .Default("");
  if (opcode.getValue() == "to_int")
    symbol = "+";
  if (symbol.empty())
    return site->emitOpError() << "unsupported static operator";
  if (tag == "unary") {
    auto operandTree = tree.getAs<ac::StaticExprAttr>("operand").getTree();
    auto a = staticTree(context, operandTree, site, rtl, bindings);
    if (failed(a))
      return failure();
    if (opcode.getValue() == "to_int")
      return *a;
    auto operand =
        rtl ? (arithmeticCall(operandTree)
                   ? *a
                   : "$signed(64'( " + *a + " ))")
            : "std::int64_t(" + *a + ")";
    return "(" + symbol.str() + "(" + operand + "))";
  }
  if (tag != "binary")
    return site->emitOpError() << "unsupported static expression";
  auto lhsTree = tree.getAs<ac::StaticExprAttr>("lhs").getTree();
  auto rhsTree = tree.getAs<ac::StaticExprAttr>("rhs").getTree();
  auto a = staticTree(context, lhsTree, site, rtl, bindings);
  auto b = staticTree(context, rhsTree, site, rtl, bindings);
  if (failed(a) || failed(b))
    return failure();
  auto signedValue = [&](const std::string &value, DictionaryAttr node) {
    if (!rtl)
      return "std::int64_t(" + value + ")";
    // The helpers already return `logic signed [63:0]`, so the cast is
    // redundant for them. Wrapping the call in a size cast would make that
    // cast's base a function call, which some consumers reject while
    // elaborating the enclosing width.
    if (arithmeticCall(node))
      return value;
    return "$signed(64'(" + value + "))";
  };
  if (opcode.getValue() == "floordiv" || opcode.getValue() == "mod")
    return arithmeticHelper(context, opcode.getValue(), rtl).str() + "(" +
           signedValue(*a, lhsTree) + ", " + signedValue(*b, rhsTree) + ")";
  if (opcode.getValue() == "shl")
    return rtl ? "(" + signedValue(*a, lhsTree) + " <<< " +
                     signedValue(*b, rhsTree) + ")"
               : "(" + signedValue(*a, lhsTree) + " * (std::int64_t{1} << " +
                     signedValue(*b, rhsTree) + "))";
  if (opcode.getValue() == "shr")
    return (rtl ? "(" + signedValue(*a, lhsTree) + " >>> " +
                      signedValue(*b, rhsTree) + ")"
                : "pyc_floordiv(" + signedValue(*a, lhsTree) +
                      ", (std::int64_t{1} << " + signedValue(*b, rhsTree) +
                      "))");
  return "(" + signedValue(*a, lhsTree) + " " + symbol.str() + " " +
         signedValue(*b, rhsTree) + ")";
}

// ---------------------------------------------------------------------------
// Native observation plan.
//
// `ac.observe` is already produced by the source importers; this plan is the
// only thing native emission adds. It turns every *occurrence* of every
// `ac.observe` site into one `gfsim::ObservationDescriptor` and records the
// slot arithmetic the generated `Work()` needs.
//
// Layout. For a module definition D let S(D) be the number of descriptors one
// lane of D contributes and W(D) = S(D) + sum(shape(c) * W(c)) over its child
// occurrences, i.e. the number of descriptors one lane of D contributes
// together with its whole instance subtree. An occurrence O with L lanes owns
// the contiguous block [base, base + L*W(D)). Lane `l` of O stages site `s`
// into `base + l*S(D) + s`, and the i-th child occurrence of D starts at
// `base + L * (S(D) + sum over j < i of shape_j * W(D_j))`. Every occurrence of
// a definition therefore shares one generated code path, and the parent hands
// its children a runtime base; no occurrence identity is baked into a shared
// class.
//
// Descriptor order. `ObservationSlots::Configure` requires the table to be
// strictly increasing in (ownerKey, registrationKey, siteKey, stableOrdinal,
// kind). Keys are assigned in exactly the block order above: `ownerKey`
// advances per (occurrence, lane) and `stableOrdinal` is the slot index, so the
// generated order is already sorted and stays globally unique.
// ---------------------------------------------------------------------------
FailureOr<ac::ModuleOp> observationRoot(HardwareEmitContext &context) {
  auto systems = context.package.getOps<ac::SystemOp>();
  if (!llvm::hasSingleElement(systems))
    return context.package.emitOpError() << "one system required";
  auto system = *systems.begin();
  auto callee = system.getEntry().getAs<FlatSymbolRefAttr>("callee");
  auto root = callee ? dyn_cast_or_null<ac::ModuleOp>(
                           context.analysis.lookupDefinition(callee.getValue()))
                     : ac::ModuleOp();
  if (!root)
    return system.emitOpError() << "root module is unresolved";
  return root;
}
FailureOr<ObservationEmissionPlan>
buildObservationPlan(HardwareEmitContext &context) {
  ObservationEmissionPlan plan;
  // Full hardware validation is performed by prepareImpl before emission.
  // Without observations, no descriptor geometry needs to be instantiated.
  bool hasObservations = false;
  context.package.walk([&](ac::SourceObserveOp) { hasObservations = true; });
  if (!hasObservations)
    return plan;
  auto root = observationRoot(context);
  if (failed(root))
    return failure();
  llvm::DenseMap<Attribute, uint64_t> registrationKeys;
  llvm::DenseMap<Attribute, uint64_t> identityKeys;
  uint64_t nextSiteKey = 0;
  llvm::SetVector<Operation *> reached;
  std::function<LogicalResult(ac::ModuleOp, const ac::HardwareBindings &)>
      collect = [&](ac::ModuleOp definition,
                    const ac::HardwareBindings &bindings) -> LogicalResult {
    if (!reached.insert(definition))
      return success();
    if (failed(ac::detail::verifyModuleObservationIdentities(definition)))
      return failure();
    struct Group {
      ac::SourceObserveOp observe;
      uint64_t registrationRank, ordinal, identityRank, valueCount;
    };
    SmallVector<Group> groups;
    SmallVector<ObservationEmissionSite> sites;
    for (Operation &op : definition.getBody().front()) {
      auto observe = dyn_cast<ac::SourceObserveOp>(op);
      if (!observe)
        continue;
      auto identity = op.getAttrOfType<DictionaryAttr>("ac.observation_id");
      auto key = [&](Attribute value,
                     llvm::DenseMap<Attribute, uint64_t> &table) {
        auto found = table.find(value);
        if (found == table.end())
          found = table.try_emplace(value, table.size()).first;
        return found->second;
      };
      uint64_t registrationKey =
          key(identity.get("registration"), registrationKeys);
      uint64_t identityKey = key(identity, identityKeys);
      groups.push_back({observe, registrationKey,
                        static_cast<uint64_t>(
                            identity.getAs<IntegerAttr>("ordinal").getInt()),
                        identityKey,
                        std::max<std::size_t>(1, observe.getValues().size())});
    }
    llvm::sort(groups, [](const Group &a, const Group &b) {
      return std::tie(a.registrationRank, a.ordinal, a.identityRank) <
             std::tie(b.registrationRank, b.ordinal, b.identityRank);
    });
    for (const auto &group : groups) {
      auto observe = group.observe;
      uint64_t siteKey = nextSiteKey++;
      // A site with no hardware value operand still publishes once, which is
      // the same placeholder rule the source importer applies to a
      // literal-only `log`.
      bool gauge = observe.getKind() == "report";
      for (uint64_t index = 0; index < group.valueCount; ++index)
        sites.push_back({observe, static_cast<unsigned>(index),
                         index < observe.getValues().size(), gauge,
                         group.registrationRank, siteKey});
    }
    plan.definitions[definition] = std::move(sites);
    const auto &parent = bindings;
    for (Operation &op : definition.getBody().front()) {
      if (!isa<ac::InstanceOp, ac::CollectionOp>(op))
        continue;
      auto *callee =
          isa<ac::InstanceOp>(op)
              ? context.analysis.resolveCallee(cast<ac::InstanceOp>(op))
              : context.analysis.resolveCallee(cast<ac::CollectionOp>(op));
      auto child = dyn_cast_or_null<ac::ModuleOp>(callee);
      uint64_t shape = 1;
      if (auto collection = dyn_cast<ac::CollectionOp>(op)) {
        auto extents =
            context.analysis.resolveShape(collection.getShape(), parent, &op);
        if (failed(extents))
          return failure();
        for (uint64_t extent : *extents) {
          if (extent != 0 &&
              shape > std::numeric_limits<uint64_t>::max() / extent)
            return op.emitOpError()
                   << "native observation lane count overflows";
          shape *= extent;
        }
      }
      auto bindings =
          isa<ac::InstanceOp>(op)
              ? context.analysis.bindInstance(cast<ac::InstanceOp>(op), parent)
              : context.analysis.bindInstance(cast<ac::CollectionOp>(op),
                                              parent);
      if (failed(bindings))
        return failure();
      auto *site = &plan.children[definition].emplace_back(
          ObservationEmissionChild{&op, child, shape});
      (void)site;
      if (child &&
          failed(collect(child, cast<ac::HardwareBindings>(*bindings))))
        return failure();
    }
    return success();
  };
  auto rootBindings = context.rootBindings();
  if (failed(rootBindings) || failed(collect(*root, *rootBindings)))
    return failure();
  llvm::DenseSet<Operation *> active;
  std::function<FailureOr<uint64_t>(Operation *)> width =
      [&](Operation *definition) -> FailureOr<uint64_t> {
    if (!definition)
      return uint64_t{0};
    if (auto found = plan.subtreeWidth.find(definition);
        found != plan.subtreeWidth.end())
      return found->second;
    if (!active.insert(definition).second)
      return definition->emitOpError()
             << "recursive instantiation is not supported by native "
                "observation emission";
    uint64_t total = plan.definitions[definition].size();
    for (const ObservationEmissionChild &child : plan.children[definition]) {
      auto nested = width(child.definition);
      if (failed(nested))
        return failure();
      if (child.shape != 0 &&
          *nested > std::numeric_limits<uint64_t>::max() / child.shape)
        return definition->emitOpError()
               << "native observation descriptor count overflows";
      uint64_t block = child.shape * *nested;
      if (block > std::numeric_limits<uint64_t>::max() - total)
        return definition->emitOpError()
               << "native observation descriptor count overflows";
      total += block;
    }
    active.erase(definition);
    plan.subtreeWidth[definition] = total;
    return total;
  };
  if (failed(width(*root)))
    return failure();
  uint64_t ownerKey = 0;
  using InstancePath = SmallVector<std::pair<Operation *, uint64_t>>;
  std::function<LogicalResult(ac::ModuleOp, ArrayRef<InstancePath>,
                              const ac::HardwareBindings &)>
      layout = [&](ac::ModuleOp definition, ArrayRef<InstancePath> paths,
                   const ac::HardwareBindings &bindings) -> LogicalResult {
    uint64_t lanes = paths.size();
    auto sites = plan.definitions.find(definition);
    uint64_t units = sites == plan.definitions.end() ? 0 : sites->second.size();
    llvm::DenseMap<Operation *, SmallVector<ac::InstanceOp>> logicalSuffixes;
    if (sites != plan.definitions.end())
      for (const auto &site : sites->second) {
        if (logicalSuffixes.contains(site.op))
          continue;
        auto logical = ac::detail::resolveObservationOwner(
            context.analysis, cast<ac::SourceObserveOp>(site.op), bindings, {});
        if (failed(logical))
          return failure();
        logicalSuffixes.try_emplace(site.op, std::move(logical->path));
      }
    for (uint64_t lane = 0; lane < lanes; ++lane) {
      if (sites != plan.definitions.end())
        for (const ObservationEmissionSite &site : sites->second) {
          if (plan.table.size() >= std::numeric_limits<std::uint32_t>::max())
            return definition.emitOpError()
                   << "native observation ordinal exceeds u32";
          InstancePath logicalPath(paths[lane]);
          for (auto instance : logicalSuffixes.find(site.op)->second)
            logicalPath.push_back({instance, 0});
          plan.occurrences.push_back(
              {site, plan.table.size(), paths[lane], std::move(logicalPath)});
          plan.table.push_back({plan.table.size(), ownerKey,
                                site.registrationKey, site.siteKey,
                                site.gauge ? 1u : 0u});
          if (!site.gauge)
            ++plan.events;
        }
      ++ownerKey;
    }
    auto &bases = plan.childBaseUnits[definition];
    for (const ObservationEmissionChild &child : plan.children[definition]) {
      // Geometry remains definition-local. Actual binding-dependent shape
      // changes cannot reuse the first layout for an observed subtree.
      if (auto collection = dyn_cast<ac::CollectionOp>(child.op);
          collection && plan.subtreeWidth.lookup(child.definition) != 0) {
        auto extents = context.analysis.resolveShape(collection.getShape(),
                                                     bindings, collection);
        if (failed(extents))
          return failure();
        uint64_t shape = 1;
        for (auto extent : *extents) {
          if (extent != 0 &&
              shape > std::numeric_limits<uint64_t>::max() / extent)
            return collection.emitOpError()
                   << "native observation lane count overflows";
          shape *= extent;
        }
        if (shape != child.shape)
          return collection.emitOpError()
                 << "binding-dependent observation geometry is unsupported";
      }
      bases.push_back(units);
      uint64_t block = child.shape * plan.subtreeWidth.lookup(child.definition);
      if (block > std::numeric_limits<uint64_t>::max() - units)
        return definition.emitOpError()
               << "native observation descriptor count overflows";
      units += block;
      if (child.definition) {
        SmallVector<InstancePath> childPaths;
        for (const auto &path : paths)
          for (uint64_t lane = 0; lane < child.shape; ++lane) {
            childPaths.push_back(path);
            childPaths.back().emplace_back(child.op, lane);
          }
        auto childBindings =
            isa<ac::InstanceOp>(child.op)
                ? context.analysis.bindInstance(cast<ac::InstanceOp>(child.op),
                                                bindings)
                : context.analysis.bindInstance(
                      cast<ac::CollectionOp>(child.op), bindings);
        if (failed(childBindings) ||
            failed(layout(child.definition, childPaths, *childBindings)))
          return failure();
      }
    }
    return success();
  };
  const InstancePath rootPath;
  if (failed(layout(*root, ArrayRef<InstancePath>(rootPath), *rootBindings)))
    return failure();
  for (std::size_t index = 1; index < plan.table.size(); ++index) {
    const auto &previous = plan.table[index - 1];
    const auto &current = plan.table[index];
    if (!(std::tie(previous[1], previous[2], previous[3], previous[0]) <
          std::tie(current[1], current[2], current[3], current[0])))
      return context.package.emitOpError()
             << "native observation descriptors are not strictly ordered";
    if (previous[0] == current[0])
      return context.package.emitOpError()
             << "native observation stable ordinals are not unique";
  }
  return plan;
}
} // namespace
HardwareEmitContext::HardwareEmitContext(ModuleOp package,
                                         ac::HardwareAnalysis &analysis,
                                         bool physical)
    : package(package), analysis(analysis), physical_(physical) {}
unsigned HardwareEmitContext::parallelDepth() {
  const char *value = ::getenv("PYC_PARALLEL_DEPTH");
  const long depth = value ? std::strtol(value, nullptr, 10) : 0;
  return depth > 0 ? static_cast<unsigned>(depth) : 0;
}

unsigned HardwareEmitContext::parallelLevel(mlir::Operation *definition) const {
  if (!parallelLevelsReady_) {
    parallelLevelsReady_ = true;
    mlir::ModuleOp packageHandle = package;
    auto systems = packageHandle.getOps<ac::SystemOp>();
    if (!systems.empty()) {
      auto system = *systems.begin();
      if (auto entry = system.getEntry().getAs<mlir::FlatSymbolRefAttr>("callee"))
        if (auto *root = analysis.lookupDefinition(entry.getValue())) {
          llvm::SmallVector<std::pair<mlir::Operation *, unsigned>, 16> queue;
          parallelLevels_[root] = 0;
          queue.emplace_back(root, 0u);
          while (!queue.empty()) {
            auto [module, level] = queue.pop_back_val();
            llvm::SmallVector<mlir::Operation *, 8> children;
            // A Collection is one independent subtree like an Instance (its
            // elements stay in one task), so it counts once when deciding
            // whether this definition branches.
            for (mlir::Operation &op : module->getRegion(0).front().getOperations()) {
              mlir::Operation *callee = nullptr;
              if (auto instance = mlir::dyn_cast<ac::InstanceOp>(op))
                callee = analysis.resolveCallee(instance);
              else if (auto collection = mlir::dyn_cast<ac::CollectionOp>(op))
                callee = analysis.resolveCallee(collection);
              if (callee && llvm::isa<ac::ModuleOp>(callee))
                children.push_back(callee);
            }
            const bool branching = children.size() > 1;
            for (mlir::Operation *child : children) {
              const unsigned childLevel = level + (branching ? 1u : 0u);
              auto it = parallelLevels_.find(child);
              if (it == parallelLevels_.end() || childLevel < it->second) {
                parallelLevels_[child] = childLevel;
                queue.emplace_back(child, childLevel);
              }
            }
          }
        }
    }
  }
  auto it = parallelLevels_.find(definition);
  return it == parallelLevels_.end() ? ~0u : it->second;
}

LogicalResult HardwareEmitContext::prepare() { return prepareImpl(false); }
LogicalResult HardwareEmitContext::prepareNativeChecks() {
  return prepareImpl(true);
}
const ac::HardwareSourceCheckPlan &HardwareEmitContext::sourceChecks() const {
  assert(sourceChecks_ && "emission context must be prepared");
  return *sourceChecks_;
}
bool HardwareEmitContext::managesChecks() {
  return causalClocks() || batchesPhysicalEvents() ||
         (!physical_ &&
          (isSystem() || (sourceChecks_ && (sourceChecks_->hasChecks() ||
                                          sourceChecks_->managedSampling))));
}
bool HardwareEmitContext::batchesPhysicalEvents() const {
  return physical_ && namedDomains_;
}
bool HardwareEmitContext::resetIfOne() const {
  return sourceChecks().resetSemantics == ac::HardwareResetSemantics::IfOne;
}
std::string HardwareEmitContext::cppReset(StringRef expression) const {
  return resetIfOne() ? "gfsim::interpretReset(" + expression.str() +
                            ", gfsim::ResetSemantics::IfOne)"
                      : expression.str();
}
FailureOr<SmallVector<std::string>>
HardwareEmitContext::cppRegisterPolicy(Operation *occurrence) const {
  auto policy = ac::getRegisterPolicy(occurrence);
  if (failed(policy))
    return failure();
  return SmallVector<std::string>{
      policy->edge == ac::RegisterEdge::Posedge
          ? "gfsim::RegisterEdge::Posedge"
          : "gfsim::RegisterEdge::Negedge",
      policy->resetKind == ac::RegisterResetKind::None
          ? "gfsim::RegisterResetKind::None"
      : policy->resetKind == ac::RegisterResetKind::Async
          ? "gfsim::RegisterResetKind::Async"
          : "gfsim::RegisterResetKind::Sync",
      policy->resetPolarity == ac::RegisterResetPolarity::Low
          ? "gfsim::RegisterResetPolarity::Low"
          : "gfsim::RegisterResetPolarity::High",
      resetIfOne() ? "gfsim::ResetSemantics::IfOne"
                   : "gfsim::ResetSemantics::Strict",
      policy->hasInitial ? "true" : "false"};
}
std::string HardwareEmitContext::rtlReset(StringRef expression) const {
  return resetIfOne() ? "((" + expression.str() + ") === 1'b1)"
                      : expression.str();
}
LogicalResult HardwareEmitContext::prepareImpl(bool allowSourceChecks) {
  sourceChecks_.reset();
  clockSources_.reset();
  names_.clear();
  if (!package)
    return failure();
  // Building the plan includes full package verification. Retain that result
  // instead of verifying and expanding the same occurrence closure twice.
  auto inventory = physical_ ? ac::HardwareOccurrenceInventory::AllReachable
                             : ac::HardwareOccurrenceInventory::Required;
  auto checks = analysis.getSourceCheckPlan({}, inventory);
  if (failed(checks))
    return failure();
  namedDomains_ = ac::usesNamedHardwareDomains(package);
  if (package.walk([](ac::ClockSourceOp) { return WalkResult::interrupt(); })
          .wasInterrupted()) {
    auto sources = ac::getHardwareClockSourcePlan(package);
    if (failed(sources))
      return failure();
    if (sources->maxWaveDepth != 0)
      clockSources_ = std::move(*sources);
  }
  // The C++ native observation plan prepares through `prepareNativeChecks()`
  // and then re-closes the one instrumentation op it still cannot emit. This
  // shared gate stays closed for `ac.observe` because the Verilog target has no
  // observation channel yet, and a silently dropped observation is
  // exactly what the fail-closed contract forbids.
  auto unsupported = package.walk([&](Operation *op) {
    if ((allowSourceChecks || !isa<ac::SourceObserveOp>(op)) &&
        (allowSourceChecks || !isa<ac::SourceExpectOp>(op)))
      return WalkResult::advance();
    op->emitOpError() << "hardware instrumentation emission is not implemented";
    return WalkResult::interrupt();
  });
  if (unsupported.wasInterrupted())
    return failure();
  auto root = rootBindings();
  if (failed(root))
    return failure();
  auto checkInteger = [&](Attribute value, Operation *site) -> LogicalResult {
    auto integer = dyn_cast<ac::MathIntAttr>(value);
    if (!integer)
      return success();
    llvm::APSInt number(integer.getCanonicalValue());
    if (llvm::APSInt::compareValues(number,
                                    llvm::APSInt("-9223372036854775808")) < 0 ||
        llvm::APSInt::compareValues(number,
                                    llvm::APSInt("9223372036854775807")) > 0)
      return site->emitOpError()
             << "symbolic static arithmetic exceeds the emitted signed 64-bit "
                "domain; closed expressions are evaluated exactly";
    return success();
  };
  std::function<LogicalResult(Attribute, const ac::HardwareBindings &,
                              Operation *, bool)>
      inspect;
  inspect = [&](Attribute attribute, const ac::HardwareBindings &bindings,
                Operation *site, bool symbolic) -> LogicalResult {
    if (auto expression = dyn_cast_or_null<ac::StaticExprAttr>(attribute)) {
      bool demand = symbolic || !isClosedStatic(expression);
      if (!demand)
        return success();
      auto value = analysis.evaluateStatic(expression, bindings, site);
      if (failed(value) || failed(checkInteger(*value, site)))
        return failure();
      auto tree = expression.getTree();
      auto op = tree.getAs<StringAttr>("operator");
      if (op && (op.getValue() == "shl" || op.getValue() == "shr")) {
        auto count = analysis.evaluateStatic(
            tree.getAs<ac::StaticExprAttr>("rhs"), bindings, site);
        if (failed(count))
          return failure();
        auto integer = dyn_cast<ac::MathIntAttr>(*count);
        if (!integer || llvm::APSInt::compareValues(
                            llvm::APSInt(integer.getCanonicalValue()),
                            llvm::APSInt("63")) >= 0)
          return site->emitOpError() << "symbolic static shift count must be "
                                        "below 63 in both emitted targets";
      }
      if (op && (op.getValue() == "floordiv" || op.getValue() == "mod")) {
        auto lhs = analysis.evaluateStatic(
                 tree.getAs<ac::StaticExprAttr>("lhs"), bindings, site),
             rhs = analysis.evaluateStatic(
                 tree.getAs<ac::StaticExprAttr>("rhs"), bindings, site);
        if (failed(lhs) || failed(rhs))
          return failure();
        if (cast<ac::MathIntAttr>(*lhs).getCanonicalValue() ==
                "-9223372036854775808" &&
            cast<ac::MathIntAttr>(*rhs).getCanonicalValue() == "-1")
          return site->emitOpError() << "symbolic static division exceeds the "
                                        "emitted signed 64-bit domain";
      }
      auto kind = tree.getAs<StringAttr>("kind");
      if (kind && kind.getValue() == "select") {
        auto condition = tree.getAs<ac::StaticExprAttr>("condition");
        if (failed(inspect(condition, bindings, site, true)))
          return failure();
        auto selected = analysis.evaluateStatic(condition, bindings, site);
        if (failed(selected))
          return failure();
        return inspect(tree.getAs<ac::StaticExprAttr>(
                           cast<BoolAttr>(*selected).getValue() ? "yes" : "no"),
                       bindings, site, true);
      }
      if (op && (op.getValue() == "and_bool" || op.getValue() == "or_bool")) {
        auto lhs = tree.getAs<ac::StaticExprAttr>("lhs");
        if (failed(inspect(lhs, bindings, site, true)))
          return failure();
        auto selected = analysis.evaluateStatic(lhs, bindings, site);
        if (failed(selected))
          return failure();
        bool value = cast<BoolAttr>(*selected).getValue();
        if ((op.getValue() == "and_bool" && !value) ||
            (op.getValue() == "or_bool" && value))
          return success();
        return inspect(tree.getAs<ac::StaticExprAttr>("rhs"), bindings, site,
                       true);
      }
      return inspect(tree, bindings, site, true);
    }
    if (auto type = dyn_cast_or_null<TypeAttr>(attribute)) {
      if (auto function = dyn_cast<FunctionType>(type.getValue())) {
        for (Type value : function.getInputs())
          if (failed(inspect(TypeAttr::get(value), bindings, site, false)))
            return failure();
        for (Type value : function.getResults())
          if (failed(inspect(TypeAttr::get(value), bindings, site, false)))
            return failure();
      }
      if (auto table = dyn_cast<ac::TableType>(type.getValue())) {
        if (failed(inspect(table.getShape(), bindings, site, false)))
          return failure();
        return inspect(TypeAttr::get(table.getElementType()), bindings, site,
                       false);
      }
      if (auto bits = dyn_cast<ac::BitsType>(type.getValue()))
        return inspect(bits.getWidth(), bindings, site, false);
    }
    if (auto dict = dyn_cast_or_null<DictionaryAttr>(attribute))
      for (auto field : dict)
        if (field.getName() != "origin" && field.getName() != "location" &&
            failed(inspect(field.getValue(), bindings, site, symbolic)))
          return failure();
    if (auto array = dyn_cast_or_null<ArrayAttr>(attribute))
      for (auto child : array)
        if (failed(inspect(child, bindings, site, symbolic)))
          return failure();
    return success();
  };
  auto checkWidth = [&](Type type, const ac::HardwareBindings &bindings,
                        Operation *site,
                        uint64_t multiplicity) -> LogicalResult {
    if (!isa<ac::BitsType, ac::StructType, ac::EnumType, ac::TypeParamType,
             ac::TableType>(type))
      return success();
    auto width = analysis.getPackedWidth(type, bindings, site);
    if (failed(width))
      return failure();
    if (*width > std::numeric_limits<unsigned>::max() / multiplicity)
      return site->emitOpError()
             << "hardware payload plane including enclosing collections "
                "exceeds the current Runtime bit-width capacity";
    return success();
  };
  std::function<LogicalResult(ac::ModuleOp, const ac::HardwareBindings &,
                              uint64_t)>
      capabilities;
  llvm::DenseSet<Operation *> checkedConcreteDefinitions;
  capabilities = [&](ac::ModuleOp module, const ac::HardwareBindings &bindings,
                     uint64_t multiplicity) -> LogicalResult {
    for (auto &value : bindings.integers) {
      auto actual = value.second;
      if (auto expr = dyn_cast<ac::StaticExprAttr>(actual)) {
        auto evaluated = analysis.evaluateStatic(expr, bindings, module);
        if (failed(evaluated))
          return failure();
        actual = *evaluated;
      }
      if (failed(checkInteger(actual, module)))
        return failure();
    }
    auto result = module.walk([&](Operation *op) {
      for (auto attr : op->getAttrs())
        if (failed(inspect(attr.getValue(), bindings, op, false)))
          return WalkResult::interrupt();
      for (Type type : op->getResultTypes())
        if (failed(inspect(TypeAttr::get(type), bindings, op, false)))
          return WalkResult::interrupt();
      for (Type type : op->getOperandTypes())
        if (failed(inspect(TypeAttr::get(type), bindings, op, false)))
          return WalkResult::interrupt();
      return WalkResult::advance();
    });
    if (result.wasInterrupted())
      return failure();
    for (Type type : module.getFunctionType().getInputs())
      if (failed(checkWidth(type, bindings, module, multiplicity)))
        return failure();
    for (Type type : module.getFunctionType().getResults())
      if (failed(checkWidth(type, bindings, module, multiplicity)))
        return failure();
    auto widths = module.walk([&](Operation *op) {
      for (Type type : op->getResultTypes())
        if (failed(checkWidth(type, bindings, op, multiplicity)))
          return WalkResult::interrupt();
      return WalkResult::advance();
    });
    if (widths.wasInterrupted())
      return failure();
    for (auto &op : module.getBody().front()) {
      if (auto queue = dyn_cast<ac::InstanceOp>(op);
          queue && ac::isQueueInstance(queue)) {
        auto config = analysis.resolveQueue(queue, bindings);
        if (failed(config))
          return failure();
        if (config->depth > uint64_t(std::numeric_limits<int64_t>::max()))
          return op.emitOpError()
                 << "queue depth exceeds emitted signed 64-bit indexing";
        if (!multiplicity ||
            config->tokenCardinality >
                std::numeric_limits<uint64_t>::max() / multiplicity)
          return op.emitOpError() << "queue family token geometry overflows";
        auto elementWidth =
            analysis.getPackedWidth(config->tokenElementType, bindings, &op);
        if (failed(elementWidth))
          return failure();
        // Tables hold independent scalar wires: round each scalar first, not
        // the packed token. These bytes estimate storage, never hardware
        // layout.
        uint64_t scalarBytes =
            ((*elementWidth - 1) / 64 + 1) * 3 * sizeof(uint64_t);
        if (config->tokenCardinality >
            std::numeric_limits<uint64_t>::max() / scalarBytes)
          return op.emitOpError() << "queue token representation overflows";
        uint64_t tokenBytes = config->tokenCardinality * scalarBytes;
        uint64_t capacity = std::numeric_limits<std::ptrdiff_t>::max();
        // Seven control planes (168), Current/Pending metadata (32/8), and a
        // completion word (8) per lane; 128 reserves the shared owner. Besides
        // D slots, retain Pending, two data pin planes and two token buffers.
        // Delayed availability adds D u64 deadlines plus tick, maturity cursor
        // and eligible count (24). Pending timing flags use its existing
        // reserve.
        uint64_t laneCapacity = (capacity - 128) / multiplicity;
        bool delayed = config->availabilityLatency > 1;
        uint64_t fixedBytes = delayed ? 240 : 216;
        if (laneCapacity <= fixedBytes)
          return op.emitOpError()
                 << "queue storage including enclosing collections exceeds "
                    "the current Runtime object capacity";
        uint64_t remaining = laneCapacity - fixedBytes;
        if (delayed) {
          if (config->depth > remaining / sizeof(uint64_t))
            return op.emitOpError()
                   << "queue storage including enclosing collections exceeds "
                      "the current Runtime object capacity";
          remaining -= config->depth * sizeof(uint64_t);
        }
        // Subtract reserved token copies before comparing depth: neither D+5
        // nor the combined payload/timing/family allocation can overflow.
        uint64_t tokenCapacity = remaining / tokenBytes;
        if (tokenCapacity < 5 || config->depth > tokenCapacity - 5)
          return op.emitOpError()
                 << "queue storage including enclosing collections exceeds "
                    "the current Runtime object capacity";
        continue;
      }
      if (!isa<ac::InstanceOp, ac::CollectionOp>(op))
        continue;
      auto child =
          isa<ac::InstanceOp>(op)
              ? analysis.bindInstance(cast<ac::InstanceOp>(op), bindings)
              : analysis.bindInstance(cast<ac::CollectionOp>(op), bindings);
      if (failed(child))
        return failure();
      for (const auto &binding : child->integers) {
        Attribute value = binding.second;
        if (auto expression = dyn_cast<ac::StaticExprAttr>(value)) {
          auto evaluated = analysis.evaluateStatic(expression, *child, &op);
          if (failed(evaluated))
            return failure();
          value = *evaluated;
        }
        if (failed(checkInteger(value, &op)))
          return failure();
      }
      uint64_t childMultiplicity = multiplicity;
      if (auto collection = dyn_cast<ac::CollectionOp>(op)) {
        auto shape =
            analysis.resolveShape(collection.getShape(), bindings, &op);
        if (failed(shape))
          return failure();
        for (uint64_t extent : *shape) {
          if (childMultiplicity > std::numeric_limits<uint64_t>::max() / extent)
            return op.emitOpError() << "enclosing collection multiplicity "
                                       "overflows target storage indexing";
          childMultiplicity *= extent;
        }
      }
      // Storage arrays are not port planes. Check their concrete host-index
      // capacity too, before a generated std::array bound can overflow.
      auto primitive = analysis.getPrimitiveKind(child->owner);
      if (primitive == "sync_mem" || primitive == "sync_mem_dp" ||
          primitive == "byte_mem") {
        Attribute rawDepth = child->integers.lookup("DEPTH");
        if (auto expr = dyn_cast<ac::StaticExprAttr>(rawDepth)) {
          auto value = analysis.evaluateStatic(expr, *child, &op);
          if (failed(value))
            return failure();
          rawDepth = *value;
        }
        auto integer = dyn_cast<ac::MathIntAttr>(rawDepth);
        if (!integer)
          return op.emitOpError() << "memory depth is unresolved";
        llvm::APSInt depthValue(integer.getCanonicalValue());
        if (depthValue.isNegative() || depthValue.isZero() ||
            depthValue.getActiveBits() > 63)
          return op.emitOpError()
                 << "memory depth exceeds target storage indexing";
        auto typeName = cast<StringAttr>(
            child->owner->getAttrOfType<ArrayAttr>("type_parameters")[0]);
        auto bits = analysis.getPackedWidth(
            child->types.lookup(typeName.getValue()), *child, &op);
        if (failed(bits))
          return failure();
        uint64_t wordBytes = ((*bits - 1) / 64 + 1) * 8;
        uint64_t entryBytes = primitive == "byte_mem" ? 1 : wordBytes;
        uint64_t readPorts = primitive == "sync_mem_dp" ? 2 : 1;
        // Upper bound for the fixed mask/read/pending bookkeeping in the
        // owning kernels; this is a resource estimate, not packed bit layout.
        uint64_t overhead =
            128 + wordBytes * (3 * readPorts + 2) + ((*bits - 1) / 8 + 1);
        uint64_t capacity = std::numeric_limits<std::ptrdiff_t>::max();
        uint64_t perLaneLimit = capacity / childMultiplicity;
        if (overhead >= perLaneLimit ||
            depthValue.getZExtValue() > (perLaneLimit - overhead) / entryBytes)
          return op.emitOpError()
                 << "memory storage including enclosing collections exceeds "
                    "the current Runtime object capacity";
      }
      if (auto def = dyn_cast<ac::ModuleOp>(child->owner))
        if (failed(capabilities(def, *child, childMultiplicity)))
          return failure();
    }
    if (module.getParameters().empty() && module.getTypeParameters().empty())
      checkedConcreteDefinitions.insert(module);
    return success();
  };
  if (failed(capabilities(cast<ac::ModuleOp>(root->owner), *root, 1)))
    return failure();
  // Every non-generic definition emits a concrete scalar wrapper, even when the
  // selected root does not instantiate it. Validate that emitted closure too;
  // unbound generic definitions must not acquire facts from their defaults.
  for (auto definition : analysis.getDefinitions()) {
    if (!definition.getParameters().empty() ||
        !definition.getTypeParameters().empty() ||
        checkedConcreteDefinitions.contains(definition))
      continue;
    ac::HardwareBindings bindings;
    bindings.owner = definition;
    if (failed(capabilities(definition, bindings, 1)))
      return failure();
  }
  CppNameScope cpp;
  llvm::StringSet<> rtl, rtlTypes;
  // Validate the complete nominal declaration closure shared by both targets.
  for (Operation &op : package.getBody()->getOperations()) {
    Type type;
    if (auto enumeration = dyn_cast<ac::EnumOp>(op))
      type = ac::EnumType::get(op.getContext(), enumeration.getSymNameAttr());
    else if (auto record = dyn_cast<ac::StructOp>(op))
      type = ac::StructType::get(op.getContext(), record.getSymNameAttr());
    else
      continue;
    if (failed(checkWidth(type, {}, &op, 1)))
      return failure();
    auto cppName = cppType(type, &op), rtlName = rtlType(type, &op);
    if (failed(cppName) || failed(rtlName) ||
        failed(cpp.insert(*cppName, &op)))
      return failure();
    // RTL typedefs share pycircuit_types, separately from global module names.
    if (!rtlTypes.insert(*rtlName).second)
      return op.emitOpError() << "emitted hardware name collision";
  }
  for (auto definition : analysis.getDefinitions()) {
    Operation *site = definition;
    auto symbol = definition.getSymName();
    auto q = qualified(symbol, site, "::");
    auto r = qualified(symbol, site, "_");
    if (failed(q) || failed(r))
      return failure();
    SmallVector<StringRef> pieces;
    StringRef(*q).split(pieces, "::");
    EmitNames names;
    names.cppQualified = "::" + *q;
    names.cppClass = pieces.back().str();
    names.cppNamespace = q->substr(0, q->size() - pieces.back().size());
    if (names.cppNamespace.ends_with("::"))
      names.cppNamespace.resize(names.cppNamespace.size() - 2);
    // Source identifiers beginning with pyc_ are encoded by the shared
    // legalizer. Generated symbols live in that disjoint, non-hex subdomain.
    names.cppFamilyClass = "pyc_family_" + names.cppClass;
    names.cppFamilyQualified =
        "::" + (names.cppNamespace.empty() ? "" : names.cppNamespace + "::") +
        names.cppFamilyClass;
    names.rtl = "ac_" + *r;
    auto owner = sourceOwnerComponents(definition.getSourceOwner(),
                                       [&] { return site->emitOpError(); });
    if (failed(owner))
      return failure();
    auto header = sourcePathName(owner->filePath, ".hpp",
                                 [&] { return site->emitOpError(); });
    auto source = sourcePathName(owner->filePath, ".cpp",
                                 [&] { return site->emitOpError(); });
    auto v = sourcePathName(owner->filePath, ".v",
                            [&] { return site->emitOpError(); });
    if (failed(header) || failed(source) || failed(v))
      return failure();
    names.header = *header;
    names.source = *source;
    names.verilog = *v;
    if (failed(cpp.insert(names.cppQualified, site)) ||
        failed(cpp.insert(names.cppFamilyQualified, site)))
      return failure();
    if (!rtl.insert(names.rtl).second)
      return site->emitOpError() << "emitted hardware name collision";
    // Owners may intentionally share a basename; grouping checks unequal
    // owners.
    names_.try_emplace(site, std::move(names));
  }
  if (physical_) {
    auto projection = analysis.getPhysicalProjection(*checks);
    if (failed(projection))
      return failure();
    physicalProjection_ = *projection;
  }
  sourceChecks_ = std::move(*checks);
  return success();
}
const EmitNames &HardwareEmitContext::names(Operation *definition) const {
  return names_.find(definition)->second;
}
FailureOr<std::string>
HardwareEmitContext::cppFormalName(StringRef name, Operation *site) const {
  auto legalized = identifier(name, site);
  if (failed(legalized))
    return failure();
  return "pyc_formal_" + *legalized;
}
FailureOr<std::string>
HardwareEmitContext::rtlFormalName(StringRef name, Operation *site) const {
  auto legalized = identifier(name, site);
  if (failed(legalized))
    return failure();
  return "pyc_parameter_" + *legalized;
}
FailureOr<std::string> HardwareEmitContext::staticValue(ac::StaticExprAttr expr,
                                                        Operation *site) const {
  return staticTree(*this, expr.getTree(), site, false);
}
bool HardwareEmitContext::isClosedStatic(
    Attribute expr, const ac::HardwareBindings &bindings) const {
  if (isa_and_nonnull<ac::MathIntAttr>(expr))
    return true;
  return closedStatic(expr, bindings, this,
                      bindings.owner ? bindings.owner : package.operator->());
}
FailureOr<std::string>
HardwareEmitContext::staticRtlValue(Attribute expr,
                                    Operation *site) const {
  if (auto integer = dyn_cast<ac::MathIntAttr>(expr))
    return integer.getCanonicalValue().str();
  return staticTree(*this, cast<ac::StaticExprAttr>(expr).getTree(), site, true);
}
FailureOr<std::string>
HardwareEmitContext::staticValue(ac::StaticExprAttr expr,
                                 const ac::HardwareBindings &bindings,
                                 Operation *site) const {
  return staticTree(*this, expr.getTree(), site, false, &bindings);
}
FailureOr<std::string> HardwareEmitContext::unsignedStaticValue(
    ac::StaticExprAttr expression, Operation *site, bool rtl,
    const ac::HardwareBindings &bindings) const {
  if (isClosedStatic(expression, bindings)) {
    auto value = analysis.evaluateStatic(expression, bindings, site);
    if (failed(value))
      return failure();
    auto integer = dyn_cast<ac::MathIntAttr>(*value);
    if (!integer)
      return site->emitOpError()
             << "unsigned static value requires a positive integer fitting u64";
    llvm::APSInt number(integer.getCanonicalValue());
    if (number.isNegative() || number.isZero() || number.getActiveBits() > 64)
      return site->emitOpError()
             << "unsigned static value requires a positive integer fitting u64";
    auto decimal = integer.getCanonicalValue().str();
    return rtl ? "64'd" + decimal : decimal + "ULL";
  }
  // Queue analysis proves demanded symbolic values positive; prepare retains
  // the signed arithmetic/actual limits for those expressions. Preserve formal
  // names here and convert only the resulting value to the unsigned parameter.
  auto text = staticTree(*this, expression.getTree(), site, rtl, &bindings);
  if (failed(text))
    return failure();
  return rtl ? "$unsigned(64'(" + *text + "))" : "std::uint64_t(" + *text + ")";
}
FailureOr<std::string>
HardwareEmitContext::cppType(Type type, const ac::HardwareBindings &bindings,
                             Operation *site) const {
  auto resolved = analysis.resolveType(type, bindings, site);
  if (failed(resolved))
    return failure();
  if (auto bits = dyn_cast<ac::BitsType>(*resolved)) {
    auto value = staticValue(bits.getWidth(), bindings, site);
    if (failed(value))
      return failure();
    return "gfsim::Bits<" + *value + ">";
  }
  return cppType(*resolved, site);
}
FailureOr<std::string> HardwareEmitContext::cppType(Type type,
                                                    Operation *site) const {
  if (auto bits = dyn_cast<ac::BitsType>(type)) {
    auto width = staticValue(bits.getWidth(), site);
    if (failed(width))
      return failure();
    return "gfsim::Bits<" + *width + ">";
  }
  if (auto table = dyn_cast<ac::TableType>(type)) {
    auto element = cppType(table.getElementType(), site);
    if (failed(element))
      return failure();
    std::string result = "gfsim::table<" + *element;
    for (auto raw : table.getShape()) {
      auto extent = staticValue(cast<ac::StaticExprAttr>(raw), site);
      if (failed(extent))
        return failure();
      result += ", " + *extent;
    }
    return result + ">";
  }
  if (auto param = dyn_cast<ac::TypeParamType>(type))
    return cppFormalName(param.getName().getValue(), site);
  if (auto enumeration = dyn_cast<ac::EnumType>(type)) {
    if (failed(analysis.resolveEnum(enumeration, site)))
      return failure();
    auto q = qualified(enumeration.getName().getValue(), site, "::");
    if (failed(q))
      return failure();
    return "::" + *q;
  }
  if (auto record = dyn_cast<ac::StructType>(type)) {
    auto q = qualified(record.getName().getValue(), site, "::");
    if (failed(q))
      return failure();
    return "::" + *q;
  }
  return site->emitOpError() << "unsupported C++ hardware type";
}
FailureOr<std::string> HardwareEmitContext::rtlType(Type type,
                                                    Operation *site) const {
  if (auto bits = dyn_cast<ac::BitsType>(type)) {
    auto width = staticTree(*this, bits.getWidth().getTree(), site, true);
    if (failed(width))
      return failure();
    return "logic [(" + *width + ")-1:0]";
  }
  if (auto table = dyn_cast<ac::TableType>(type)) {
    auto width = payloadWidth(table, site, true);
    if (failed(width))
      return failure();
    return "logic [(" + *width + ")-1:0]";
  }
  if (auto param = dyn_cast<ac::TypeParamType>(type))
    return rtlFormalName(param.getName().getValue(), site);
  Operation *declaration;
  if (auto enumeration = dyn_cast<ac::EnumType>(type)) {
    if (failed(analysis.resolveEnum(enumeration, site)))
      return failure();
    declaration = analysis.lookupEnum(enumeration);
  } else if (auto record = dyn_cast<ac::StructType>(type)) {
    declaration = analysis.lookupStruct(record);
  } else {
    return site->emitOpError() << "unsupported RTL hardware type";
  }
  if (!declaration)
    return site->emitOpError() << "unresolved RTL nominal type";
  auto q = qualified(SymbolTable::getSymbolName(declaration).getValue(), site,
                     "_");
  if (failed(q))
    return failure();
  if (rtlPackage)
    rtlPackage->types.insert(declaration);
  return "pycircuit_types::ac_" + *q + "_t";
}
FailureOr<std::string>
HardwareEmitContext::cppInstanceType(ac::InstanceOp instance) const {
  auto *callee = analysis.resolveCallee(instance);
  if (!callee)
    return instance.emitOpError() << "unresolved C++ callee";
  std::string result;
  auto kind = analysis.getPrimitiveKind(callee);
  if (!kind.empty())
    result = "::gfsim::" + kind.str();
  else
    result = names(callee).cppQualified;
  SmallVector<std::string> actuals;
  auto appendTypes = [&]() -> LogicalResult {
    for (auto raw : instance.getTypeArguments()) {
      auto type = cppType(cast<TypeAttr>(raw).getValue(), instance);
      if (failed(type))
        return failure();
      actuals.push_back(*type);
    }
    return success();
  };
  if (!kind.empty() && failed(appendTypes()))
    return failure();
  ac::HardwareBindings parent;
  parent.owner = instance->getParentOp();
  auto bindings = analysis.bindInstance(instance, parent);
  if (failed(bindings))
    return failure();
  for (auto raw : callee->getAttrOfType<ArrayAttr>("parameters")) {
    auto name = cast<DictionaryAttr>(raw).getAs<StringAttr>("name");
    auto value = bindings->integers.lookup(name.getValue());
    if (auto integer = dyn_cast<ac::MathIntAttr>(value))
      actuals.push_back(integer.getCanonicalValue().str());
    else {
      auto rendered =
          staticValue(cast<ac::StaticExprAttr>(value), *bindings, instance);
      if (failed(rendered))
        return failure();
      actuals.push_back(*rendered);
    }
  }
  if (kind.empty() && failed(appendTypes()))
    return failure();
  if (!actuals.empty())
    result += "<" + join(actuals, ",") + ">";
  return result;
}
template <class Occurrence>
static FailureOr<std::string>
rtlOccurrenceParameters(const HardwareEmitContext &context,
                        Occurrence instance) {
  SmallVector<std::string> assignments;
  Operation *callee = context.analysis.resolveCallee(instance);
  const bool primitive = !context.analysis.getPrimitiveKind(callee).empty();
  auto formals = callee->getAttrOfType<ArrayAttr>("parameters");
  if (primitive) {
    for (auto [i, raw] : llvm::enumerate(instance.getParameters())) {
      DictionaryAttr formal = cast<DictionaryAttr>(formals[i]);
      auto name = formal.getAs<StringAttr>("name");
      auto value = staticTree(context, cast<ac::StaticExprAttr>(raw).getTree(),
                              instance, true);
      auto id = identifier(name.getValue(), instance);
      if (failed(value) || failed(id))
        return failure();
      assignments.push_back("." + *id + "(" + *value + ")");
    }
  } else {
    // Generated definitions declare value parameters before type parameters.
    // Positional overrides avoid a named override colliding with a local type
    // name. Reuse binding/substitution to materialize every declared default;
    // empty positional parameter slots are not portable SystemVerilog.
    ac::HardwareBindings parent;
    parent.owner = instance->getParentOp();
    auto bindings = context.analysis.bindInstance(instance, parent);
    if (failed(bindings))
      return failure();
    for (auto raw : formals) {
      auto name = cast<DictionaryAttr>(raw).getAs<StringAttr>("name");
      auto value = bindings->integers.lookup(name.getValue());
      if (auto integer = dyn_cast<ac::MathIntAttr>(value)) {
        assignments.push_back(integer.getCanonicalValue().str());
      } else {
        auto rendered =
            staticTree(context, cast<ac::StaticExprAttr>(value).getTree(),
                       instance, true, &*bindings);
        if (failed(rendered))
          return failure();
        assignments.push_back(*rendered);
      }
    }
  }
  auto typeFormals = callee->getAttrOfType<ArrayAttr>("type_parameters");
  for (auto [i, raw] : llvm::enumerate(instance.getTypeArguments())) {
    auto type = context.rtlType(cast<TypeAttr>(raw).getValue(), instance);
    if (failed(type))
      return failure();
    auto formalName = cast<StringAttr>(typeFormals[i]).getValue();
    if (primitive) {
      auto id = identifier(formalName, instance);
      if (failed(id))
        return failure();
      assignments.push_back("." + *id + "(" + *type + ")");
    } else {
      assignments.push_back(*type);
    }
  }
  return assignments.empty() ? std::string()
                             : " #( " + join(assignments, ", ") + " )";
}
FailureOr<std::string>
HardwareEmitContext::rtlInstanceParameters(ac::InstanceOp instance) const {
  return rtlOccurrenceParameters(*this, instance);
}
FailureOr<std::string>
HardwareEmitContext::rtlInstanceParameters(ac::CollectionOp collection) const {
  return rtlOccurrenceParameters(*this, collection);
}
FailureOr<std::string> HardwareEmitContext::cppWireExpression(
    Value value, const ac::HardwareBindings &, Operation *site) const {
  auto type = cppType(value.getType(), site);
  if (failed(type))
    return failure();
  return "gfsim::wire<" + *type + ">";
}
} // namespace acir::compiler
namespace acir::compiler {
FailureOr<ac::HardwareBindings> HardwareEmitContext::rootBindings() const {
  return ac::detail::resolveHardwareRootBindings(analysis);
}
namespace {
struct RootControlSource {
  llvm::DenseSet<unsigned> inputs;
  std::optional<unsigned> direct;
};
using RootControlKey = std::pair<Value, uint64_t>;
// This is a description of verified SSA, not another domain-admission path.
// Storage is a cut: a state-derived reset is an internal expression, never
// misreported as the data input of that storage or as a guessed reset port.
FailureOr<RootControlSource>
rootControlSource(HardwareEmitContext &context, Value value, uint64_t owner,
                  llvm::DenseSet<RootControlKey> &visiting,
                  llvm::DenseMap<RootControlKey, RootControlSource> &memo,
                  uint64_t &remaining, unsigned depth = 0) {
  auto key = std::make_pair(value, owner);
  if (auto found = memo.find(key); found != memo.end())
    return found->second;
  if (!remaining)
    return context.package.emitOpError("control metadata exceeds bounded work");
  --remaining;
  auto computed = [&]() -> FailureOr<RootControlSource> {
    const auto &plan = context.sourceChecks();
    if (depth > 256 || owner >= plan.owners.size())
      return context.package.emitOpError(
          "control metadata exceeds bounded hierarchy");
    if (!visiting.insert(key).second)
      return RootControlSource{};
    auto cleanup = llvm::make_scope_exit([&] { visiting.erase(key); });
    const auto &scope = plan.owners[owner];
    if (auto argument = dyn_cast<BlockArgument>(value)) {
      auto *parent = argument.getOwner()->getParentOp();
      if (auto rule = dyn_cast<ac::RuleOp>(parent))
        return rootControlSource(context,
                                 rule.getCaptures()[argument.getArgNumber()],
                                 owner, visiting, memo, remaining, depth + 1);
      if (parent == scope.definition) {
        if (scope.parent)
          return rootControlSource(
              context,
              scope.path.back().allocation->getOperand(argument.getArgNumber()),
              *scope.parent, visiting, memo, remaining, depth + 1);
        auto layout = ac::getModulePortLayout(scope.definition);
        if (failed(layout))
          return failure();
        if (argument.getArgNumber() >= layout->sourceInputCount)
          return RootControlSource{};
        RootControlSource result;
        result.direct = argument.getArgNumber();
        result.inputs.insert(*result.direct);
        return result;
      }
      return RootControlSource{};
    }
    auto result = cast<OpResult>(value);
    auto *op = result.getOwner();
    if (auto rule = dyn_cast<ac::RuleOp>(op))
      return rootControlSource(context,
                               cast<ac::YieldOp>(rule.getBody().front().back())
                                   .getOperand(result.getResultNumber()),
                               owner, visiting, memo, remaining, depth + 1);
    SmallVector<std::pair<Value, uint64_t>> operands;
    bool forwarding =
        isa<ac::TableSplatOp, ac::TableCreateOp, ac::TableViewOp>(op);
    if (isa<ac::InstanceOp, ac::CollectionOp>(op)) {
      auto *callee =
          isa<ac::InstanceOp>(op)
              ? context.analysis.resolveCallee(cast<ac::InstanceOp>(op))
              : context.analysis.resolveCallee(cast<ac::CollectionOp>(op));
      if (!context.analysis.getPrimitiveKind(callee).empty())
        return RootControlSource{};
      forwarding = true;
      for (auto [index, child] : llvm::enumerate(plan.owners))
        if (child.parent == owner && !child.path.empty() &&
            child.path.back().allocation == op)
          operands.push_back(
              {cast<ac::YieldOp>(child.definition->getRegion(0).front().back())
                   .getOperand(result.getResultNumber()),
               index});
    } else if (isa<ac::TableReadOp>(op) ||
               (isa<ac::TableGetOp>(op) && result.getResultNumber() == 0)) {
      auto payload = rootControlSource(context, op->getOperand(0), owner,
                                       visiting, memo, remaining, depth + 1);
      auto selector = rootControlSource(context, op->getOperand(1), owner,
                                        visiting, memo, remaining, depth + 1);
      if (failed(payload) || failed(selector))
        return failure();
      payload->inputs.insert(selector->inputs.begin(), selector->inputs.end());
      // A dynamic or unknown index changes the selected payload, even when
      // the Table happens to have a uniform root-input origin. Retain direct
      // wiring only for a known, in-range constant selection.
      auto selected = ac::isKnownInRangeTableSelection(
          op->getOperand(0), op->getOperand(1), context.analysis,
          scope.bindings, op);
      if (failed(selected))
        return failure();
      if (!*selected)
        payload->direct.reset();
      return *payload;
    } else {
      if (auto extract = dyn_cast<ac::BitsExtractOp>(op)) {
        auto inWidth = context.analysis.getPackedWidth(
            extract.getInput().getType(), scope.bindings, op);
        auto outWidth = context.analysis.getPackedWidth(value.getType(),
                                                        scope.bindings, op);
        auto low = context.analysis.evaluateStatic(extract.getLow(),
                                                   scope.bindings, op);
        if (failed(inWidth) || failed(outWidth) || failed(low))
          return failure();
        auto integer = dyn_cast<ac::MathIntAttr>(*low);
        forwarding = integer && integer.getCanonicalValue() == "0" &&
                     *inWidth == *outWidth;
      }
      for (Value input : op->getOperands())
        operands.push_back({input, owner});
    }
    RootControlSource source;
    bool first = true;
    for (auto [input, occurrence] : operands) {
      auto part = rootControlSource(context, input, occurrence, visiting, memo,
                                    remaining, depth + 1);
      if (failed(part))
        return failure();
      source.inputs.insert(part->inputs.begin(), part->inputs.end());
      if (first)
        source.direct = part->direct;
      else if (source.direct != part->direct)
        source.direct.reset();
      first = false;
    }
    if (!forwarding)
      source.direct.reset();
    return source;
  }();
  if (succeeded(computed))
    memo.try_emplace(key, *computed);
  return computed;
}
FailureOr<llvm::json::Value> metadataValue(Attribute value, Operation *site);

FailureOr<llvm::json::Array>
domainEndpointMetadata(HardwareEmitContext &context,
                       llvm::DenseSet<unsigned> &resetInputs) {
  llvm::json::Array endpoints;
  const auto &plan = context.sourceChecks();
  const auto *clocks = context.causalClocks();
  SmallVector<unsigned> clockOwners;
  if (clocks) {
    for (const auto &entry : plan.owners) {
      unsigned owner = 0;
      for (const auto &step : entry.path) {
        auto child = clocks->occurrences[owner].children.find(step.allocation);
        if (child == clocks->occurrences[owner].children.end() ||
            !step.coordinates.empty())
          return context.package.emitOpError()
                 << "clock metadata owner is absent from the source graph";
        owner = child->second;
      }
      clockOwners.push_back(owner);
    }
  }
  llvm::DenseMap<RootControlKey, RootControlSource> memo;
  uint64_t remaining = ac::HardwareSourceCheckLimits{}.maxWorkUnits;
  auto source = [&](Value value, uint64_t owner) {
    llvm::DenseSet<RootControlKey> visiting;
    return rootControlSource(context, value, owner, visiting, memo, remaining);
  };
  auto describe = [&](uint64_t owner, Value clock, ac::RegisterEdge edge,
                      ArrayRef<ac::HardwareSamplingReset> resets,
                      StringRef kind, Operation *allocation,
                      ArrayRef<uint64_t> coordinates) -> LogicalResult {
    std::optional<unsigned> clockInput;
    DictionaryAttr clockIdentity;
    if (clocks) {
      auto id = ac::resolveHardwareClockSource(*clocks, clock, clockOwners[owner]);
      if (failed(id))
        return failure();
      clockInput = clocks->sources[*id].rootInput;
      if (!clockInput)
        clockIdentity = ac::getHardwareClockSourceIdentity(*clocks, *id);
    } else {
      auto clockSource = source(clock, owner);
      if (failed(clockSource) || !clockSource->direct)
        return context.package.emitOpError(
            "verified clock metadata has no root identity");
      clockInput = *clockSource->direct;
    }
    llvm::json::Array path, positions, resetRows;
    for (const auto &step : plan.owners[owner].path) {
      llvm::json::Array coordinates;
      for (uint64_t coordinate : step.coordinates)
        coordinates.emplace_back(coordinate);
      path.emplace_back(llvm::json::Object{
          {"instance",
           step.allocation->getAttrOfType<StringAttr>("instance_name")
               .getValue()},
          {"coordinates", std::move(coordinates)}});
    }
    for (uint64_t coordinate : coordinates)
      positions.emplace_back(coordinate);
    for (const auto &reset : resets) {
      auto origin = source(reset.value, owner);
      if (failed(origin))
        return failure();
      SmallVector<unsigned> dependencies(origin->inputs.begin(),
                                         origin->inputs.end());
      llvm::sort(dependencies);
      llvm::json::Array inputs;
      for (unsigned input : dependencies) {
        resetInputs.insert(input);
        inputs.emplace_back(input);
      }
      llvm::json::Object row{
          {"kind",
           reset.kind == ac::RegisterResetKind::Async ? "async" : "sync"},
          {"polarity",
           reset.polarity == ac::RegisterResetPolarity::Low ? "low" : "high"},
          {"input_dependencies", std::move(inputs)}};
      row["input_ordinal"] = origin->direct ? llvm::json::Value(*origin->direct)
                                            : llvm::json::Value(nullptr);
      resetRows.emplace_back(std::move(row));
    }
    llvm::json::Object row{
        {"kind", kind},
        {"owner", std::move(path)},
        {"coordinates", std::move(positions)},
        {"edge", edge == ac::RegisterEdge::Negedge ? "negedge" : "posedge"},
        {"resets", std::move(resetRows)}};
    if (clockInput) {
      row["clock_input"] = *clockInput;
    } else {
      auto identity = metadataValue(clockIdentity, context.package);
      if (failed(identity))
        return failure();
      row["clock_source"] = std::move(*identity);
    }
    row["instance"] =
        allocation ? llvm::json::Value(
                         allocation->getAttrOfType<StringAttr>("instance_name")
                             .getValue())
                   : llvm::json::Value(nullptr);
    if (allocation)
      if (auto cdc =
              allocation->getAttrOfType<DictionaryAttr>("ac.cdc_component"))
        row["cdc_role"] = cdc.getAs<StringAttr>("role").getValue();
    endpoints.emplace_back(std::move(row));
    return success();
  };
  for (const auto &sampling : plan.samplingOccurrences) {
    const auto &binding = plan.samplingBindings[sampling.bindingIndex];
    if (failed(describe(sampling.ownerOccurrence, binding.clock, binding.edge,
                        binding.resets, "transaction", nullptr, {})))
      return failure();
  }
  for (const auto &commit : plan.commits) {
    auto kind = commit.primitiveKind.getValue();
    auto *op = commit.allocation;
    ac::RegisterPolicy policy;
    if (kind == "dff" || kind == "dffe") {
      auto parsed = ac::getRegisterPolicy(op);
      if (failed(parsed))
        return failure();
      policy = *parsed;
    }
    SmallVector<ac::HardwareSamplingReset> resets;
    if (policy.resetKind != ac::RegisterResetKind::None)
      resets.push_back(
          {op->getOperand(1), policy.resetKind, policy.resetPolarity});
    if (failed(describe(commit.ownerOccurrence, op->getOperand(0), policy.edge,
                        resets, kind, op, commit.coordinates)))
      return failure();
  }
  return endpoints;
}
} // namespace
FailureOr<std::string> HardwareEmitContext::rootPortMap(bool rtl) {
  auto system = *package.getOps<ac::SystemOp>().begin();
  auto root = cast<ac::ModuleOp>(analysis.lookupDefinition(
      system.getEntry().getAs<FlatSymbolRefAttr>("callee").getValue()));
  auto bindings = rootBindings();
  auto layout = ac::getModulePortLayout(root);
  if (failed(bindings) || failed(layout))
    return failure();
  auto signature = root.getFunctionType();
  llvm::json::Array inputs, outputs, controls;
  std::optional<ac::HardwarePortDomains> portDomains;
  if (root->hasAttr("ac.port_domains")) {
    auto effective = ac::getHardwarePortDomains(root);
    if (failed(effective))
      return failure();
    portDomains = std::move(*effective);
  }
  auto clocks = root->getAttrOfType<DictionaryAttr>("ac.domain_clock_inputs");
  auto addDomain = [&](llvm::json::Object &row,
                       StringAttr domain) -> LogicalResult {
    auto clock = domain && clocks
                     ? clocks.getAs<IntegerAttr>(domain.getValue())
                     : IntegerAttr();
    row["domain"] =
        domain ? llvm::json::Value(domain.getValue()) : llvm::json::Value(nullptr);
    row["clock_input"] =
        clock ? llvm::json::Value(clock.getInt()) : llvm::json::Value(nullptr);
    if (domain && !clock && causalClocks()) {
      const auto &rootSources = causalClocks()->occurrences.front().domains;
      auto found = rootSources.find(domain.getValue());
      if (found == rootSources.end())
        return root.emitOpError() << "port domain has no verified clock source";
      auto source = metadataValue(
          ac::getHardwareClockSourceIdentity(*causalClocks(), found->second),
          root);
      if (failed(source))
        return failure();
      row["clock_source"] = std::move(*source);
    }
    return success();
  };
  auto describe = [&](Type type, StringRef name,
                      unsigned ordinal) -> FailureOr<llvm::json::Object> {
    auto wire = legalizeIdentifier(name, [&] { return root.emitOpError(); });
    auto width = analysis.getPackedWidth(type, *bindings, root);
    auto leaves = analysis.getLeaves(type, *bindings, root);
    if (failed(wire) || failed(width) || failed(leaves))
      return failure();
    llvm::json::Array fields;
    for (const auto &leaf : *leaves) {
      llvm::json::Array path;
      for (auto part : leaf.path)
        path.emplace_back(part.getValue());
      fields.emplace_back(llvm::json::Object{
          {"path", std::move(path)}, {"low", leaf.low}, {"width", leaf.width}});
    }
    return llvm::json::Object{{"ordinal", ordinal},
                              {"name", name},
                              {"wire", *wire},
                              {"width", *width},
                              {"fields", std::move(fields)}};
  };
  for (unsigned i = 0; i < layout->sourceInputCount; ++i) {
    auto row =
        describe(signature.getInput(i),
                 cast<StringAttr>(root.getInputNames()[i]).getValue(), i);
    if (failed(row))
      return failure();
    inputs.emplace_back(std::move(*row));
  }
  llvm::DenseSet<int64_t> companions;
  for (unsigned i = 0; i < layout->sourceOutputCount; ++i) {
    auto row =
        describe(signature.getResult(i),
                 cast<StringAttr>(root.getOutputNames()[i]).getValue(), i);
    if (failed(row))
      return failure();
    (*row)["availability"] = nullptr;
    int64_t companion = layout->outputValidity[i];
    if (companion >= 0) {
      auto wire = legalizeIdentifier(
          cast<StringAttr>(root.getOutputNames()[companion]).getValue(),
          [&] { return root.emitOpError(); });
      if (failed(wire))
        return failure();
      (*row)["availability"] = *wire;
      if (companions.insert(companion).second) {
        llvm::json::Object availability{{"direction", "output"},
                                        {"role", "availability"},
                                        {"wire", *wire},
                                        {"width", 1}};
        if (portDomains &&
            failed(addDomain(availability, portDomains->outputs[companion])))
          return failure();
        controls.emplace_back(std::move(availability));
      }
    }
    outputs.emplace_back(std::move(*row));
  }
  llvm::json::Object domains{{"clock", nullptr}, {"reset", nullptr}};
  if (auto domain = root->getAttrOfType<DictionaryAttr>("ac.domain_inputs"))
    for (StringRef role : {StringRef("clock"), StringRef("reset")})
      if (auto ordinal = domain.getAs<IntegerAttr>(role))
        domains[role] = ordinal.getValue().getZExtValue();
  if (namedDomains_) {
    llvm::DenseSet<unsigned> resetInputs, clockInputs;
    auto endpointMetadata = domainEndpointMetadata(*this, resetInputs);
    if (failed(endpointMetadata))
      return failure();
    domains["endpoints"] = std::move(*endpointMetadata);
    llvm::json::Array sources;
    if (auto clocks =
            root->getAttrOfType<DictionaryAttr>("ac.domain_clock_inputs"))
      for (auto row : clocks) {
        unsigned ordinal = cast<IntegerAttr>(row.getValue()).getInt();
        clockInputs.insert(ordinal);
        auto name = legalizeIdentifier(
            cast<StringAttr>(root.getInputNames()[ordinal]).getValue(),
            [&] { return root.emitOpError(); });
        if (failed(name))
          return failure();
        sources.emplace_back(
            llvm::json::Object{{"domain", row.getName().getValue()},
                               {"input_ordinal", ordinal},
                               {"wire", *name}});
      }
    domains["clock_sources"] = std::move(sources);
    if (auto *clocks = causalClocks()) {
      auto metadata = metadataValue(ac::serializeHardwareClockSources(*clocks), root);
      if (failed(metadata))
        return failure();
      domains["clock_source_plan"] = std::move(*metadata);
    }
    if (auto name = root->getAttrOfType<StringAttr>("ac.default_domain"))
      domains["default"] = name.getValue();
    else
      domains["default"] = nullptr;
    auto sampled = ac::getSystemSampleInputs(root);
    if (failed(sampled))
      return failure();
    llvm::json::Array sampledInputs;
    for (unsigned ordinal : *sampled)
      sampledInputs.emplace_back(ordinal);
    domains["sample_inputs"] = std::move(sampledInputs);
    auto defaultDomain = root->getAttrOfType<StringAttr>("ac.default_domain");
    auto annotate = [&](llvm::json::Value &value, bool input) -> LogicalResult {
      auto &row = *value.getAsObject();
      unsigned ordinal = *row.getInteger("ordinal");
      llvm::json::Array roles;
      if (input && clockInputs.contains(ordinal))
        roles.emplace_back("clock");
      if (input && resetInputs.contains(ordinal))
        roles.emplace_back("reset");
      if (roles.empty())
        roles.emplace_back("data");
      row["roles"] = std::move(roles);
      auto domain = defaultDomain;
      if (portDomains)
        domain = input ? portDomains->inputs[ordinal]
                       : portDomains->outputs[ordinal];
      if (input && clockInputs.contains(ordinal))
        domain = StringAttr();
      return addDomain(row, domain);
    };
    for (auto &row : inputs)
      if (failed(annotate(row, true)))
        return failure();
    for (auto &row : outputs)
      if (failed(annotate(row, false)))
        return failure();
  }
  if (rtl && managesChecks() && !batchesPhysicalEvents()) {
    auto control = [&](StringRef direction, StringRef role, StringRef wire,
                       unsigned width) {
      controls.emplace_back(llvm::json::Object{{"direction", direction},
                                               {"role", role},
                                               {"wire", wire},
                                               {"width", width}});
    };
    control("input", "phase", "pyc_phase", 3);
    control("input", "commit_permission", "pyc_root_commit_ok", 1);
    control("output", "check_complete", "pyc_check_complete", 1);
    control("output", "sampling_error", "pyc_sampling_error", 1);
    control("output", "local_error", "pyc_local_error", 1);
  }
  llvm::json::Value map(
      llvm::json::Object{{"schema_version", namedDomains_ ? 2 : 1},
                         {"target", rtl ? "verilog" : "cpp"},
                         {"inputs", std::move(inputs)},
                         {"outputs", std::move(outputs)},
                         {"domains", std::move(domains)},
                         {"controls", std::move(controls)}});
  std::string text;
  llvm::raw_string_ostream stream(text);
  stream << map;
  return text;
}
FailureOr<std::string> HardwareEmitContext::rootCppType() const {
  auto bindings = rootBindings();
  if (failed(bindings))
    return failure();
  auto *root = bindings->owner;
  SmallVector<std::string> arguments;
  for (auto raw : root->getAttrOfType<ArrayAttr>("parameters"))
    arguments.push_back(
        cast<ac::MathIntAttr>(
            bindings->integers.lookup(
                cast<DictionaryAttr>(raw).getAs<StringAttr>("name").getValue()))
            .getCanonicalValue()
            .str());
  for (auto raw : root->getAttrOfType<ArrayAttr>("type_parameters")) {
    auto type =
        cppType(bindings->types.lookup(cast<StringAttr>(raw).getValue()),
                *bindings, root);
    if (failed(type))
      return failure();
    arguments.push_back(*type);
  }
  auto result = names(root).cppQualified;
  if (!arguments.empty())
    result += "<" + join(arguments, ", ") + ">";
  return result;
}
FailureOr<std::string> HardwareEmitContext::rootRtlParameters() const {
  auto bindings = rootBindings();
  if (failed(bindings))
    return failure();
  auto *root = bindings->owner;
  SmallVector<std::string> arguments;
  for (auto raw : root->getAttrOfType<ArrayAttr>("parameters")) {
    auto formal = cast<DictionaryAttr>(raw);
    auto name = formal.getAs<StringAttr>("name");
    auto id = rtlFormalName(name.getValue(), root);
    if (failed(id))
      return failure();
    auto value =
        cast<ac::MathIntAttr>(bindings->integers.lookup(name.getValue()))
            .getCanonicalValue();
    arguments.push_back("." + *id + "(" + value.str() + ")");
  }
  for (auto raw : root->getAttrOfType<ArrayAttr>("type_parameters")) {
    auto name = cast<StringAttr>(raw);
    auto id = rtlFormalName(name.getValue(), root);
    auto type = rtlType(bindings->types.lookup(name.getValue()), root);
    if (failed(id) || failed(type))
      return failure();
    arguments.push_back("." + *id + "(" + *type + ")");
  }
  return arguments.empty() ? std::string()
                           : " #( " + join(arguments, ", ") + " )";
}
} // namespace acir::compiler

namespace acir::compiler {
FailureOr<std::string>
HardwareEmitContext::shapeSize(ArrayAttr shape, Operation *site, bool rtl,
                               const ac::HardwareBindings &bindings) const {
  std::string result = "1";
  for (Attribute raw : shape) {
    auto text = staticTree(*this, cast<ac::StaticExprAttr>(raw).getTree(), site,
                           rtl, &bindings);
    if (failed(text))
      return failure();
    result = "(" + result + " * (" + *text + "))";
  }
  return result;
}
FailureOr<std::string>
HardwareEmitContext::payloadWidth(Type type, Operation *site, bool rtl,
                                  const ac::HardwareBindings &bindings) const {
  auto resolved = analysis.resolveType(type, bindings, site);
  if (failed(resolved))
    return failure();
  type = *resolved;
  if (auto table = dyn_cast<ac::TableType>(type)) {
    auto count = shapeSize(table.getShape(), site, rtl, bindings);
    auto element = payloadWidth(table.getElementType(), site, rtl, bindings);
    if (failed(count) || failed(element))
      return failure();
    return "(" + *count + " * (" + *element + "))";
  }
  if (auto bits = dyn_cast<ac::BitsType>(type))
    return staticTree(*this, bits.getWidth().getTree(), site, rtl, &bindings);
  if (rtl && isa<ac::StructType, ac::EnumType>(type)) {
    // Nominal layouts are verified by common analysis. Render their finite
    // width directly: $bits(package::type) is not portable in packed ranges.
    auto width = analysis.getPackedWidth(type, bindings, site);
    if (failed(width))
      return failure();
    return std::to_string(*width);
  }
  auto text = rtl ? rtlType(type, site) : cppType(type, bindings, site);
  if (failed(text))
    return failure();
  return rtl ? "$bits(" + *text + ")"
             : "gfsim::hardware_traits<" + *text + ">::width";
}
FailureOr<std::string>
HardwareEmitContext::cppBoundModuleType(Operation *definition,
                                        const ac::HardwareBindings &bindings,
                                        Operation *site, bool kernel) const {
  StringRef kind = analysis.getPrimitiveKind(definition);
  if (kernel && kind.empty())
    return site->emitOpError()
           << "only standard storage leaves have a kernel type";
  std::string name =
      kind.empty() ? names(definition).cppQualified : "::gfsim::" + kind.str();
  if (kernel)
    name = "::gfsim::" + (kind == "sync_mem_dp" ? "sync_mem" : kind.str()) +
           "_kernel";
  SmallVector<std::string> actuals;
  auto types = [&]() -> LogicalResult {
    for (auto raw : definition->getAttrOfType<ArrayAttr>("type_parameters")) {
      auto type = bindings.types.lookup(cast<StringAttr>(raw).getValue());
      auto text = cppType(type, bindings, site);
      if (failed(text))
        return failure();
      actuals.push_back(*text);
    }
    return success();
  };
  if (!kind.empty() && failed(types()))
    return failure();
  for (auto raw : definition->getAttrOfType<ArrayAttr>("parameters")) {
    auto attr = bindings.integers.lookup(
        cast<DictionaryAttr>(raw).getAs<StringAttr>("name").getValue());
    if (auto integer = dyn_cast<ac::MathIntAttr>(attr))
      actuals.push_back(integer.getCanonicalValue().str());
    else if (auto expr = dyn_cast<ac::StaticExprAttr>(attr)) {
      auto text = staticValue(expr, bindings, site);
      if (failed(text))
        return failure();
      actuals.push_back(*text);
    } else
      return site->emitOpError() << "missing bound module integer parameter";
  }
  if (kind.empty() && failed(types()))
    return failure();
  if (!kernel && (kind == "dff" || kind == "dffe")) {
    auto contract = ac::getRegisterContract(definition);
    if (failed(contract))
      return failure();
    if (*contract == 3) {
      actuals.push_back("true");
      auto policy = cppRegisterPolicy(site);
      if (failed(policy))
        return failure();
      actuals.append(*policy);
    }
  }
  if (kernel && kind == "sync_mem_dp")
    actuals.push_back("2");
  return actuals.empty() ? name : name + "<" + join(actuals, ", ") + ">";
}
FailureOr<std::string>
HardwareEmitContext::viewIndex(ac::TableViewOp view, StringRef ordinal,
                               bool rtl,
                               const ac::HardwareBindings &bindings) const {
  auto input = cast<ac::TableType>(view.getInput().getType());
  auto output = cast<ac::TableType>(view.getResult().getType());
  auto kind = view.getKind();
  if (kind == "reshape")
    return ordinal.str();
  auto render = [&](Attribute raw) {
    return staticTree(*this, cast<ac::StaticExprAttr>(raw).getTree(), view, rtl,
                      &bindings);
  };
  auto renderedShape =
      [&](ArrayAttr shape) -> FailureOr<SmallVector<std::string>> {
    SmallVector<std::string> result;
    for (auto raw : shape) {
      auto text = render(raw);
      if (failed(text))
        return failure();
      result.push_back(*text);
    }
    return result;
  };
  auto inShape = renderedShape(input.getShape());
  auto outShape = renderedShape(output.getShape());
  if (failed(inShape) || failed(outShape))
    return failure();
  auto strides = [](ArrayRef<std::string> shape) {
    SmallVector<std::string> result(shape.size(), "1");
    for (size_t i = shape.size(); i > 1; --i)
      result[i - 2] = "(" + result[i - 1] + " * (" + shape[i - 1] + "))";
    return result;
  };
  auto inStride = strides(*inShape), outStride = strides(*outShape);
  SmallVector<std::string> coordinates;
  for (size_t i = 0; i < outShape->size(); ++i)
    coordinates.push_back("((" + ordinal.str() + " / (" + outStride[i] +
                          ")) % (" + (*outShape)[i] + "))");
  auto parameters = view.getParameters();
  std::string result = "0";
  for (size_t axis = 0; axis < inShape->size(); ++axis) {
    std::string coordinate;
    if (kind == "slice") {
      auto offset = render(parameters.getAs<ArrayAttr>("offsets")[axis]);
      auto stride = render(parameters.getAs<ArrayAttr>("strides")[axis]);
      if (failed(offset) || failed(stride))
        return failure();
      // A single output coordinate is always zero; omit a potentially huge
      // (but unobservable) static stride rather than narrowing it in C++.
      auto size = cast<ac::StaticExprAttr>(output.getShape()[axis]);
      bool singleton = false;
      if (isClosedStatic(size, bindings)) {
        auto n = analysis.evaluateStatic(size, bindings, view);
        singleton = succeeded(n) &&
                    cast<ac::MathIntAttr>(*n).getCanonicalValue() == "1";
      }
      coordinate = singleton ? *offset
                             : "(" + *offset + " + " + coordinates[axis] +
                                   " * (" + *stride + "))";
    } else if (kind == "transpose") {
      coordinate = "0";
      auto axes = parameters.getAs<ArrayAttr>("axes");
      for (size_t j = 0; j < axes.size(); ++j) {
        auto mapped = render(axes[j]);
        if (failed(mapped))
          return failure();
        coordinate += " + ((" + *mapped + ") == " + std::to_string(axis) +
                      " ? " + coordinates[j] + " : 0)";
      }
      coordinate = "(" + coordinate + ")";
    } else if (kind == "rotate") {
      auto selected = render(parameters.get("axis"));
      auto offset = render(parameters.get("offset"));
      if (failed(selected) || failed(offset))
        return failure();
      std::string shift;
      bool closedShape = llvm::all_of(input.getShape(), [&](Attribute raw) {
        return isClosedStatic(cast<ac::StaticExprAttr>(raw), bindings);
      });
      if (closedShape &&
          isClosedStatic(cast<ac::StaticExprAttr>(parameters.get("offset")),
                         bindings) &&
          isClosedStatic(cast<ac::StaticExprAttr>(parameters.get("axis")),
                         bindings)) {
        auto source = analysis.getViewSourceOrdinal(view, 0, bindings);
        auto shape = analysis.getTableShape(input, bindings, view);
        if (failed(source) || failed(shape))
          return failure();
        uint64_t stride = 1;
        for (size_t j = axis + 1; j < shape->size(); ++j)
          stride *= (*shape)[j];
        shift = std::to_string((*source / stride) % (*shape)[axis]);
      } else {
        auto offsetExpr = cast<ac::StaticExprAttr>(parameters.get("offset"));
        if (isClosedStatic(offsetExpr, bindings)) {
          auto value = analysis.evaluateStatic(offsetExpr, bindings, view);
          if (failed(value))
            return failure();
          llvm::APSInt integer(
              cast<ac::MathIntAttr>(*value).getCanonicalValue());
          bool negative = integer.isNegative();
          llvm::APInt magnitude = negative
                                      ? -integer.sext(integer.getBitWidth() + 1)
                                      : llvm::APInt(integer);
          if (rtl) {
            llvm::SmallString<256> decimal;
            magnitude.toString(decimal, 10, false);
            auto remainder =
                "(" + std::to_string(std::max(1u, magnitude.getActiveBits())) +
                "'d" + decimal.str().str() + " % (" + (*inShape)[axis] + "))";
            shift = negative ? "(" + remainder + " == 0 ? 0 : (" +
                                   (*inShape)[axis] + ")-" + remainder + ")"
                             : remainder;
          } else {
            SmallVector<std::string> words;
            for (unsigned word = 0;
                 word < std::max(1u, (magnitude.getActiveBits() + 63) / 64);
                 ++word)
              words.push_back(std::to_string(magnitude.getRawData()[word]) +
                              "ULL");
            shift = "pyc_mod_words(std::array<std::uint64_t," +
                    std::to_string(words.size()) + ">{" + join(words, ",") +
                    "}, " + (negative ? "true" : "false") + ", " +
                    (*inShape)[axis] + ")";
          }
        } else
          shift = arithmeticHelper(*this, "mod", rtl).str() + "(" + *offset +
                  ", " + (*inShape)[axis] + ")";
      }
      auto rotated = "((" + coordinates[axis] + " + (" + shift + ")) % (" +
                     (*inShape)[axis] + "))";
      coordinate = "((" + *selected + ") == " + std::to_string(axis) + " ? " +
                   rotated + " : " + coordinates[axis] + ")";
    } else
      return view.emitOpError() << "unverified table view kind";
    result += " + (" + coordinate + ") * (" + inStride[axis] + ")";
  }
  return "(" + result + ")";
}
} // namespace acir::compiler

namespace acir::compiler {
FailureOr<std::string> HardwareEmitContext::cppBoundFamilyType(
    Operation *definition, const ac::HardwareBindings &bindings,
    Operation *site, StringRef count) const {
  if (!analysis.getPrimitiveKind(definition).empty())
    return site->emitOpError()
           << "standard leaves use collection_storage of their kernel";
  auto type = cppBoundModuleType(definition, bindings, site);
  if (failed(type))
    return failure();
  auto base = names(definition).cppQualified;
  auto arguments = StringRef(*type).drop_front(base.size());
  std::string result = names(definition).cppFamilyQualified + "<" + count.str();
  if (!arguments.empty())
    result += ", " + arguments.drop_front().drop_back().str();
  return result + ">";
}

FailureOr<uint64_t>
observationPayloadWidth(HardwareEmitContext &context,
                        const ObservationEmissionOccurrence &occurrence) {
  auto rootBindings = context.rootBindings();
  if (failed(rootBindings))
    return failure();
  ac::HardwareBindings bindings = std::move(*rootBindings);
  for (auto [operation, lane] : occurrence.path) {
    (void)lane;
    auto child = isa<ac::InstanceOp>(operation)
                     ? context.analysis.bindInstance(
                           cast<ac::InstanceOp>(operation), bindings)
                     : context.analysis.bindInstance(
                           cast<ac::CollectionOp>(operation), bindings);
    if (failed(child))
      return failure();
    bindings = std::move(*child);
  }
  auto observe = cast<ac::SourceObserveOp>(occurrence.site.op);
  Value observed = occurrence.site.carriesValue
                       ? observe.getValues()[occurrence.site.valueIndex]
                       : observe.getPath();
  auto width =
      context.analysis.getPackedWidth(observed.getType(), bindings, observe);
  if (failed(width))
    return failure();
  if (*width == 0 || *width > std::numeric_limits<std::uint32_t>::max())
    return observe.emitOpError()
           << "observation payload width exceeds Runtime capacity";
  if (occurrence.site.gauge && *width > 64)
    return observe.emitOpError() << "numeric report requires at most 64 bits";
  return *width;
}
StringRef cppObservationSupport() {
  return "#include <gfsim/ObservationSlot.h>\n"
         "// Native observation binding. A generated module reaches the "
         "system-owned\n"
         "// observation slots through this handle, which the DUT binds before "
         "Build().\n"
         "struct pyc_observation_sink {\n"
         "  gfsim::ObservationSlots *slots = nullptr;\n"
         "  const gfsim::SimSystem *system = nullptr;\n"
         "};\n";
}

void appendCppObservationDescriptor(raw_ostream &out,
                                    const std::array<uint64_t, 5> &entry,
                                    unsigned valueIndex, uint64_t groupSize,
                                    uint64_t width) {
  out << "\n    {" << entry[0] << ", " << entry[1] << ", " << entry[2] << ", "
      << entry[3] << ", gfsim::ObservationKind::" << (entry[4] ? "Gauge" : "Event")
      << ", " << valueIndex << ", " << groupSize << ", " << width << "},";
}

FailureOr<std::string>
cppObservationDescriptorTable(HardwareEmitContext &context) {
  auto plan = buildObservationPlan(context);
  if (failed(plan))
    return failure();
  // An unobserved design keeps the empty configuration and emits no table at
  // all, so its generated glue stays byte-identical to the previous emitter.
  if (plan->table.empty())
    return std::string();
  std::string text;
  llvm::raw_string_ostream out(text);
  out << "static constexpr gfsim::ObservationDescriptor "
         "pyc_observation_descriptors["
      << plan->table.size() << "] = {";
  for (auto [index, entry] : llvm::enumerate(plan->table)) {
    const auto &occurrence = plan->occurrences[index];
    auto observe = cast<ac::SourceObserveOp>(occurrence.site.op);
    auto width = observationPayloadWidth(context, occurrence);
    if (failed(width))
      return failure();
    appendCppObservationDescriptor(out, entry, occurrence.site.valueIndex,
        std::max<std::size_t>(1, observe.getValues().size()), *width);
  }
  out << "\n};\n";
  out.flush();
  return text;
}
FailureOr<std::string>
cppObservationConfigureCall(HardwareEmitContext &context) {
  auto plan = buildObservationPlan(context);
  if (failed(plan))
    return failure();
  if (plan->table.empty())
    return std::string("observations_.Configure({}, 0)");
  return "observations_.Configure(pyc_observation_descriptors, " +
         std::to_string(plan->events) + ")";
}
FailureOr<std::string> cppObservationChildBase(HardwareEmitContext &context,
                                               ac::ModuleOp definition,
                                               unsigned childIndex) {
  auto plan = buildObservationPlan(context);
  if (failed(plan))
    return failure();
  auto bases = plan->childBaseUnits.find(definition);
  if (bases == plan->childBaseUnits.end() || childIndex >= bases->second.size())
    return definition.emitOpError() << "native observation child is unplanned";
  return std::to_string(bases->second[childIndex]);
}
FailureOr<uint64_t> cppObservationLaneStride(HardwareEmitContext &context,
                                             ac::ModuleOp definition) {
  auto plan = buildObservationPlan(context);
  if (failed(plan))
    return failure();
  auto sites = plan->definitions.find(definition);
  return sites == plan->definitions.end()
             ? uint64_t{0}
             : static_cast<uint64_t>(sites->second.size());
}
FailureOr<uint64_t> cppObservationSubtreeWidth(HardwareEmitContext &context,
                                               ac::ModuleOp definition) {
  auto plan = buildObservationPlan(context);
  if (failed(plan))
    return failure();
  return plan->subtreeWidth.lookup(definition);
}
LogicalResult
cppObservationStaging(HardwareEmitContext &context, ac::ModuleOp definition,
                      const ac::HardwareBindings &bindings,
                      llvm::StringRef object, llvm::StringRef count,
                      const std::function<FailureOr<std::string>(Value)> &value,
                      llvm::raw_ostream &out) {
  auto plan = buildObservationPlan(context);
  if (failed(plan))
    return failure();
  auto sites = plan->definitions.find(definition);
  if (sites == plan->definitions.end() || sites->second.empty())
    return success();
  // One staged value per descriptor, so every observed operand keeps its own
  // `ObservationDescriptor` and therefore its own globally unique ordinal.
  for (auto [index, site] : llvm::enumerate(sites->second)) {
    auto observe = cast<ac::SourceObserveOp>(site.op);
    auto path = value(observe.getPath());
    if (failed(path))
      return failure();
    auto staged =
        site.carriesValue ? value(observe.getValues()[site.valueIndex]) : path;
    if (failed(staged))
      return failure();
    Value observed = site.carriesValue ? observe.getValues()[site.valueIndex]
                                       : observe.getPath();
    auto resolvedWidth =
        context.analysis.getPackedWidth(observed.getType(), bindings, observe);
    if (failed(resolvedWidth))
      return failure();
    uint64_t width = *resolvedWidth;
    if (site.gauge && width > 64)
      return observe.emitOpError() << "numeric report requires at most 64 bits";
    auto payload = context.cppType(observed.getType(), bindings, observe);
    if (failed(payload))
      return failure();
    // A Gauge is published as the raw unsigned bit pattern because
    // `ObservationSlots::Precommit` accepts only `Unsigned` gauges; a one-bit
    // Event keeps the source `bool` shape the runner protocol carries.
    out << "    static_assert(gfsim::hardware_traits<" << *payload
        << ">::width == " << width
        << ", \"native observation width must be resolved at emission\");\n"
        << "    for (std::size_t pyc_lane = 0; pyc_lane < " << count
        << "; ++pyc_lane) {\n"
        << "      const auto pyc_observed = " << *staged
        << ".element(pyc_lane).packed();\n"
        << "      const auto pyc_observed_path = " << *path
        << ".element(pyc_lane).packed();\n"
        << "      " << object << (object.empty() ? "" : "template ")
        << "pyc_stage_observation<"
        << (site.gauge
                ? "false"
                : "(gfsim::hardware_traits<" + *payload + ">::width == 1)")
        << ">(pyc_lane, " << index
        << ", pyc_observed, pyc_observed_path.isFullyKnown(), "
        << "pyc_observed_path.isFullyKnown() && "
           "static_cast<bool>(pyc_observed_path.value().value() & 1u));\n"
        << "    }\n";
  }
  return success();
}
} // namespace acir::compiler

namespace acir::compiler {
bool HardwareEmitContext::isSystem() {
  auto entries = package.getOps<ac::SystemOp>();
  if (!llvm::hasSingleElement(entries))
    return false;
  auto callee =
      (*entries.begin()).getEntry().getAs<FlatSymbolRefAttr>("callee");
  auto *root = callee ? analysis.lookupDefinition(callee.getValue()) : nullptr;
  auto kind =
      root ? root->getAttrOfType<StringAttr>("ac.root_kind") : StringAttr();
  return kind && kind.getValue() == "system";
}
FailureOr<ObservationEmissionPlan>
observationEmissionPlan(HardwareEmitContext &context) {
  return buildObservationPlan(context);
}
namespace {
FailureOr<llvm::json::Value> metadataValue(Attribute value, Operation *site) {
  if (auto item = dyn_cast<StringAttr>(value))
    return llvm::json::Value(item.getValue());
  if (auto item = dyn_cast<FlatSymbolRefAttr>(value))
    return llvm::json::Value(item.getValue());
  if (auto item = dyn_cast<BoolAttr>(value))
    return llvm::json::Value(item.getValue());
  if (auto item = dyn_cast<IntegerAttr>(value)) {
    if (item.getValue().getActiveBits() > 64)
      return site->emitOpError() << "emission metadata integer exceeds u64";
    return llvm::json::Value(item.getValue().getZExtValue());
  }
  if (auto item = dyn_cast<ac::MathIntAttr>(value))
    return llvm::json::Value(item.getCanonicalValue());
  if (auto items = dyn_cast<ArrayAttr>(value)) {
    llvm::json::Array result;
    for (Attribute item : items) {
      auto converted = metadataValue(item, site);
      if (failed(converted))
        return failure();
      result.push_back(std::move(*converted));
    }
    return llvm::json::Value(std::move(result));
  }
  if (auto items = dyn_cast<DictionaryAttr>(value)) {
    llvm::json::Object result;
    for (auto item : items) {
      auto converted = metadataValue(item.getValue(), site);
      if (failed(converted))
        return failure();
      result[item.getName().strref()] = std::move(*converted);
    }
    return llvm::json::Value(std::move(result));
  }
  return site->emitOpError() << "unsupported emission metadata attribute";
}
std::string cppMetadataString(StringRef value) {
  std::string text;
  llvm::raw_string_ostream out(text);
  out << '"';
  out.write_escaped(value, false);
  out << '"';
  return text;
}
} // namespace
FailureOr<std::string> emissionMetadataJson(Attribute value, Operation *site) {
  auto converted = metadataValue(value, site);
  if (failed(converted))
    return failure();
  std::string text;
  llvm::raw_string_ostream out(text);
  out << *converted;
  return text;
}
static FailureOr<std::string>
observationSiteMetadataJson(DictionaryAttr identity, Operation *site) {
  if (failed(ac::detail::verifyObservationID(
          identity, [&] { return site->emitOpError(); })))
    return failure();
  Builder builder(site->getContext());
  return emissionMetadataJson(
      builder.getDictionaryAttr(
          {builder.getNamedAttr("site", identity.get("site")),
           builder.getNamedAttr("invocation", identity.get("invocation")),
           builder.getNamedAttr("ordinal", identity.get("ordinal"))}),
      site);
}

FailureOr<std::string>
observationSiteMetadataJson(ac::SourceObserveOp observe) {
  return observationSiteMetadataJson(
      observe->getAttrOfType<DictionaryAttr>("ac.observation_id"), observe);
}

LogicalResult appendCppObservationMetadata(
    raw_ostream &out, Operation *op, DictionaryAttr identity,
    DictionaryAttr specification, StringRef kind, StringRef instance,
    uint64_t ordinal, bool carriesValue, unsigned valueIndex, uint64_t groupSize) {
  auto site = observationSiteMetadataJson(identity, op);
  if (failed(site))
    return failure();
  auto registration = emissionMetadataJson(identity.get("registration"), op);
  auto spec = emissionMetadataJson(specification, op);
  if (failed(registration) || failed(spec))
    return failure();
  auto report = specification.getAs<StringAttr>("name");
  out << "    {" << ordinal << ", " << cppMetadataString(kind) << ", "
      << cppMetadataString(instance) << ", " << cppMetadataString(*registration)
      << ", " << cppMetadataString(*site) << ", " << cppMetadataString(*spec)
      << ", " << (carriesValue ? "true" : "false") << ", "
      << cppMetadataString(report ? report.getValue() : StringRef()) << ", "
      << valueIndex << ", " << groupSize << "},\n";
  return success();
}
FailureOr<std::string>
observationInstance(const ObservationEmissionOccurrence &occurrence) {
  std::string path = "root";
  for (auto [operation, lane] : occurrence.logicalOwnerPath) {
    auto name = operation->getAttrOfType<StringAttr>("instance_name");
    if (!name)
      return operation->emitOpError() << "instance has no name";
    path += "/" + name.getValue().str();
    if (isa<ac::CollectionOp>(operation))
      path += "[" + std::to_string(lane) + "]";
  }
  auto id = occurrence.site.op->getAttrOfType<DictionaryAttr>("ac.observation_id");
  if (auto suffix = id.getAs<ArrayAttr>("flattened_owner"))
    for (Attribute component : suffix)
      path += "/" + cast<StringAttr>(component).getValue().str();
  return path;
}

FailureOr<std::string>
cppObservationRunnerMetadata(HardwareEmitContext &context) {
  auto plan = buildObservationPlan(context);
  auto root = observationRoot(context);
  if (failed(plan) || failed(root))
    return failure();
  std::string text;
  llvm::raw_string_ostream out(text);
  out << "inline std::span<const gfsim::RunnerObservation> "
         "pyc_observation_metadata() {\n";
  if (plan->occurrences.empty()) {
    out << "  return {};\n}\n";
    return text;
  }
  out << "  static const gfsim::RunnerObservation entries[] = {\n";
  for (const auto &entry : plan->occurrences) {
    auto observe = cast<ac::SourceObserveOp>(entry.site.op);
    auto identity = observe->getAttrOfType<DictionaryAttr>("ac.observation_id");
    if (!identity)
      return observe.emitOpError() << "observation identity is missing";
    auto registration =
        emissionMetadataJson(identity.get("registration"), observe);
    auto site = observationSiteMetadataJson(observe);
    auto spec = emissionMetadataJson(observe.getSpec(), observe);
    auto instance = observationInstance(entry);
    if (failed(registration) || failed(site) || failed(spec) || failed(instance))
      return failure();
    auto report = observe.getSpec().getAs<StringAttr>("name");
    out << "    {" << entry.ordinal << ", "
        << cppMetadataString(observe.getKind()) << ", "
        << cppMetadataString(*instance) << ", "
        << cppMetadataString(*registration) << ", " << cppMetadataString(*site)
        << ", " << cppMetadataString(*spec) << ", "
        << (entry.site.carriesValue ? "true" : "false") << ", "
        << cppMetadataString(report ? report.getValue() : StringRef()) << ", "
        << entry.site.valueIndex << ", "
        << std::max<std::size_t>(1, observe.getValues().size()) << "},\n";
  }
  out << "  };\n  return entries;\n}\n";
  return text;
}
} // namespace acir::compiler
