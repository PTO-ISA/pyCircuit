#include "Target/GFIRToCpp/Analysis/BuildModel.h"

#include "Target/Common/Metadata.h"
#include "Target/GFIRToCpp/Model/TypedPlan.h"
#include "Target/Common/Names.h"
#include "Target/GFIRToCpp/Support/CppSupport.h"
#include "pycircuit/Dialect/GFIR/GFIROps.h"
#include "pycircuit/Dialect/GFIR/StructuredProgram.h"

#include "llvm/ADT/SmallPtrSet.h"
#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/StringSet.h"
#include "llvm/Support/JSON.h"
#include "llvm/Support/raw_ostream.h"

#include <optional>
#include <utility>

using namespace mlir;

namespace acir::gfir_to_cpp {
namespace {

LogicalResult unsupported(Operation *op, llvm::StringRef detail) {
  return op->emitOpError() << "is outside the structured C++ subset: "
                           << detail;
}

// Root and module attributes define the interface of the emitted project.
// Body operations and instance bindings are checked by the shared analysis.
LogicalResult admitAttributes(Operation *op) {
  static const llvm::StringRef module[] = {
      "sym_name", "function_type", "source_owner", "input_names",
      "output_names", "domains", "ref_formals", "ac.static_loops"};
  static const llvm::StringRef root[] = {
      "callee", "kind", "domains", "execution_policy", "system_samples",
      "ac.system_samples", "functional_step"};
  auto allowed = isa<gfir::ModuleOp>(op) ? llvm::ArrayRef(module)
                                         : llvm::ArrayRef(root);
  for (const NamedAttribute &attribute : op->getAttrDictionary())
    if (!llvm::is_contained(allowed, attribute.getName().strref()))
      return unsupported(op, "an unhandled attribute '" +
                                 attribute.getName().str() + "'");
  return success();
}

// The width of an ac.bits type that is a literal in 1..64. Anything else is
// refused at the site, each condition with its own reason.
FailureOr<unsigned> observationWidth(mlir::Type type, Operation *site) {
  auto [width, flaw] = bitsWidthOf(type);
  switch (flaw) {
  case WidthFlaw::NotBits:
    (void)unsupported(site, "only ac.bits observation values are supported");
    return failure();
  case WidthFlaw::NotLiteral:
    (void)unsupported(site, "a width that is not a literal");
    return failure();
  case WidthFlaw::OutsideRange:
    (void)unsupported(site, "an observation width outside 1..64");
    return failure();
  case WidthFlaw::None:
    break;
  }
  return *width;
}

std::string compactJson(const llvm::json::Value &value) {
  std::string text;
  llvm::raw_string_ostream out(text);
  out << value;
  return text;
}

struct Builder {
  mlir::ModuleOp package;
  const gfir::StructuredProgram &program;
  const ac::HardwareAnalysis &hardware;
  CppModel model;
  llvm::SmallPtrSet<Operation *, 8> clocked;

  LogicalResult run();
  LogicalResult planModules();
  LogicalResult analyzeRoot();
  LogicalResult resolveScopes();
  LogicalResult declareModule(unsigned index);
  LogicalResult recordObservation(Operation *op, Module &module, Rule &rule);
};

LogicalResult Builder::run() {
  model.sourceSites = package->getAttrOfType<ArrayAttr>("ac.source_sites");
  model.hierarchy = std::make_shared<TypedPlan>(program, hardware.getDeclarations());
  for (const auto &definition : program.definitions)
    if (definition.clocked)
      clocked.insert(definition.module);
  // Check package-level declarations before planning the definitions.
  for (Operation &item : package->getRegion(0).front())
    if (!isa<gfir::ModuleOp, gfir::RootOp>(item) &&
        !isTypeOrResource(&item))
      return unsupported(&item, "an unsupported package-level operation");
  for (Operation &item : package->getRegion(0).front()) {
    if (!isa<gfir::ModuleOp>(item))
      continue;
    auto symbol = item.getAttrOfType<StringAttr>("sym_name");
    if (!symbol)
      return item.emitOpError("has no symbol");
    if (model.bySymbol.contains(symbol.getValue()))
      return item.emitOpError("duplicates a module symbol");
    model.bySymbol.try_emplace(symbol.getValue(),
                               static_cast<unsigned>(model.modules.size()));
    Module module;
    module.op = &item;
    module.symbol = symbol.getValue().str();
    model.modules.push_back(std::move(module));
  }
  if (model.modules.empty())
    return package.emitOpError("structured C++ emission requires a module");
  if (failed(analyzeRoot()))
    return failure();
  // Pass one registers every definition, so that an instance can name one
  // that the package lists later.
  for (unsigned index = 0; index < model.modules.size(); ++index)
    if (failed(declareModule(index)))
      return failure();
  if (failed(resolveScopes()))
    return failure();
  return planModules();
}

// The namespaces come from the Python package and the file path, the classes
// from the definition symbols. A namespace and a class of one name in one
// scope are one C++ name for two kinds of entity, which no compiler accepts;
// a module Counter.py beside a class Counter of the same package is the
// ordinary way to get there. Every definition is declared by now, so their
// final qualified names are compared here, against the namespace paths the
// package opens and against each other. Such a namespace takes the encoded
// spelling of its component in every definition below it, and the files keep
// their paths; a class never changes its name. A namespace that was renamed
// can then meet a class of the new spelling, so the comparison repeats until
// nothing changes.
LogicalResult Builder::resolveScopes() {
  for (bool changed = true; changed;) {
    changed = false;
    llvm::StringSet<> opened;
    for (const Module &module : model.modules)
      for (size_t depth = 1; depth <= module.namespaces.size(); ++depth)
        opened.insert(acir::target::join(
            llvm::ArrayRef(module.namespaces).take_front(depth), "::"));
    llvm::StringSet<> defined;
    for (const Module &module : model.modules) {
      llvm::SmallVector<std::string, 4> scope(module.namespaces);
      scope.push_back(module.className);
      const std::string name = acir::target::join(scope, "::");
      if (!defined.insert(name).second)
        return unsupported(module.op,
                           "a definition name that collides with another "
                           "definition of the package");
      if (!opened.contains(name))
        continue;
      const size_t depth = scope.size();
      for (Module &below : model.modules) {
        if (below.namespaces.size() < depth)
          continue;
        bool inside = true;
        for (size_t position = 0; position < depth; ++position)
          inside &= below.namespaces[position] == scope[position];
        if (inside)
          below.namespaces[depth - 1] =
              acir::target::encodedIdentifier(scope.back());
      }
      changed = true;
    }
  }
  return success();
}

LogicalResult Builder::analyzeRoot() {
  llvm::SmallVector<Operation *, 1> roots;
  for (Operation &item : package->getRegion(0).front())
    if (isa<gfir::RootOp>(item))
      roots.push_back(&item);
  if (roots.size() != 1)
    return package.emitOpError(
        "structured C++ emission requires exactly one gfir.root");
  model.root = roots.front();
  Operation *op = model.root;
  auto reject = [&](llvm::StringRef detail) {
    (void)unsupported(op, detail);
    return failure();
  };
  if (failed(admitAttributes(op)))
    return failure();
  auto callee = op->getAttrOfType<FlatSymbolRefAttr>("callee");
  const auto found = callee ? model.bySymbol.find(callee.getValue())
                            : model.bySymbol.end();
  if (found == model.bySymbol.end())
    return reject("a root that is not a module definition");
  model.rootModule = found->second;
  auto kind = op->getAttrOfType<StringAttr>("kind");
  if (!kind || (kind.getValue() != "system" && kind.getValue() != "module"))
    return reject("expected a System or Module root");
  if (kind.getValue() == "module")
    model.ports.emplace();
  auto domains = op->getAttrOfType<ArrayAttr>("domains");
  auto domain = domains && domains.size() == 1
                    ? mlir::dyn_cast<DictionaryAttr>(domains[0])
                    : nullptr;
  auto clock = domain ? domain.getAs<DictionaryAttr>("clock") : nullptr;
  auto reset = domain ? domain.getAs<DictionaryAttr>("reset") : nullptr;
  auto edge = domain ? domain.getAs<StringAttr>("edge") : nullptr;
  auto generated = [](DictionaryAttr pin, llvm::StringRef name) {
    auto value = pin ? pin.getAs<StringAttr>("generated") : nullptr;
    return value && value.getValue() == name;
  };
  // A pure port module still participates in the same Step protocol. No
  // storage or physical clock input is required to evaluate a combinational graph.
  bool combinational = model.ports.has_value() && domains && domains.empty() &&
                       !program.definitions[program.rootIndex].clocked;
  if (!combinational && (!generated(clock, "pyc_clk") || !generated(reset, "pyc_rst") ||
                         !edge || edge.getValue() != "rising"))
    return reject("a generated clock and reset sampled on a single rising "
                  "edge");
  if (op->getAttr("system_samples") || op->getAttr("ac.system_samples") ||
      op->getAttr("functional_step"))
    return reject("explicitly sampled System inputs or a functional step");
  if (auto policy = op->getAttrOfType<DictionaryAttr>("execution_policy"))
    if (auto policyReset = policy.getAs<StringAttr>("reset"))
      model.resetSemantics = policyReset.getValue().str();
  // The Runtime reports the policy in every result record and knows these two.
  if (model.resetSemantics != "strict" && model.resetSemantics != "if_one")
    return reject("a reset policy the Runtime does not implement");
  return success();
}

LogicalResult Builder::declareModule(unsigned index) {
  Module &module = model.modules[index];
  Operation *op = module.op;
  auto error = [&] { return op->emitOpError(); };
  auto reject = [&](llvm::StringRef detail) {
    (void)unsupported(op, detail);
    return failure();
  };
  if (failed(admitAttributes(op)))
    return failure();
  auto domains = op->getAttrOfType<ArrayAttr>("domains");
  if ((!domains || domains.size() != 1) &&
      (clocked.contains(op) || (domains && !domains.empty())))
    return reject("exactly one clock domain is required");
  auto owner = op->getAttrOfType<DictionaryAttr>("source_owner");
  auto components = acir::target::sourceOwnerComponents(owner, error);
  auto className = [&]() -> FailureOr<std::string> {
    if (failed(components))
      return failure();
    return acir::target::sourceDefinitionName(
        FlatSymbolRefAttr::get(op->getAttrOfType<StringAttr>("sym_name")),
        components->moduleName, error);
  }();
  if (failed(className))
    return failure();
  module.className = *className;
  module.source = {
      owner.getAs<StringAttr>("package").getValue().str(),
      owner.getAs<StringAttr>("path").getValue().str()};
  // A definition named like a generated member would turn that member into a
  // constructor or hide the type inside its own class.
  if (isGeneratedMember(module.className))
    return reject("a definition name that collides with a generated member");
  switch (macroKind(module.className)) {
  case MacroKind::HeaderMacro:
    return reject("a definition name that spells a macro of the included "
                  "headers");
  case MacroKind::ReservedPrefix:
    return reject("a definition name that spells a macro of the included "
                  "headers (a prefix the Runtime reserves)");
  case MacroKind::None:
    break;
  }
  for (auto [position, component] : llvm::enumerate(components->namespaces)) {
    auto legal = acir::target::legalizeIdentifier(component, error);
    if (failed(legal))
      return failure();
    if (isReservedNamespace(*legal))
      return reject("a namespace name that the generated code reserves");
    switch (macroKind(*legal)) {
    case MacroKind::HeaderMacro:
      return reject("a namespace name that spells a macro of the included "
                    "headers");
    case MacroKind::ReservedPrefix:
      return reject("a namespace name that spells a macro of the included "
                    "headers (a prefix the Runtime reserves)");
    case MacroKind::None:
      break;
    }
    // The top-level namespace shares the global scope with the C library,
    // which declares functions of some names there. Such a name takes the
    // spelling every other unusable name gets; deeper levels are nested and
    // share nothing.
    if (position == 0 && isCLibraryGlobalName(*legal))
      *legal = acir::target::encodedIdentifier(component);
    module.namespaces.push_back(std::move(*legal));
  }
  llvm::SmallVector<std::string> path(components->filePath.begin(),
                                      components->filePath.end());
  path.push_back(module.className);
  auto headerPath = acir::target::sourcePathName(path, ".hpp", error);
  auto sourcePath = acir::target::sourcePathName(path, ".cpp", error);
  if (failed(headerPath) || failed(sourcePath))
    return failure();
  module.headerPath = std::move(*headerPath);
  module.sourcePath = std::move(*sourcePath);
  return success();
}

// Where an observation was authored and registered. Its identity follows the
// site in ac.source_sites, never a traversal index, so that it survives
// unrelated rewrites of the package.
LogicalResult Builder::recordObservation(Operation *op, Module &module,
                                         Rule &rule) {
  Observation observation;
  observation.op = op;
  for (Value value : op->getOperands()) {
    auto width = observationWidth(value.getType(), op);
    if (failed(width))
      return failure();
    observation.widths.push_back(*width);
  }
  auto spec = acir::target::emissionMetadataJson(
      op->getAttrOfType<DictionaryAttr>("spec"), op);
  if (failed(spec))
    return failure();
  observation.spec = *spec;
  observation.registration = compactJson(llvm::json::Object{
      {"definition", module.symbol},
      {"rule", rule.symbol},
      {"ordinal", static_cast<std::int64_t>(rule.observations.size())}});
  auto reference = op->getAttrOfType<DenseI32ArrayAttr>("source_site");
  llvm::StringRef refusal;
  auto site = acir::target::resolveSourceSite(
      model.sourceSites,
      reference ? reference.asArrayRef() : llvm::ArrayRef<int32_t>(), &refusal);
  if (failed(site))
    return unsupported(op, refusal.str());
  observation.site =
      compactJson(llvm::json::Value(acir::target::sourceSiteJson(*site)));
  observation.firstSlot = module.ownSites;
  module.ownSites += observation.groupSize();
  rule.observations.push_back(std::move(observation));
  return success();
}

LogicalResult Builder::planModules() {
  if (failed(planTypedModel(model, hardware)))
    return failure();
  for (auto &module : model.modules) {
    for (Rule &rule : module.rules) {
      auto scan = rule.op->walk([&](gfir::EffectOp effect) {
        if (effect.getKind() == "assert")
          return WalkResult::advance();
        if (effect.getKind() != "log" || effect->getParentOfType<gfir::LoopOp>() ||
            effect->hasAttr("logical_owner")) {
          effect.emitOpError("expected a non-repeating Rule log or assertion");
          return WalkResult::interrupt();
        }
        if (failed(recordObservation(effect, module, rule)))
          return WalkResult::interrupt();
        return WalkResult::advance();
      });
      if (scan.wasInterrupted())
        return failure();
    }
  }
  for (unsigned id : model.outputOrder) {
    Module &module = model.modules[id];
    module.subtreeSites = module.ownSites;
    for (auto &child : module.instances)
      module.subtreeSites += child.multiplicity() * model.modules[child.definition].subtreeSites;
  }
  return planObservations(model);
}

} // namespace

FailureOr<CppModel> buildCppModel(const ac::HardwareAnalysis &hardware,
                                  const gfir::StructuredProgram &program,
                                  bool staticLoopReuse) {
  Builder builder{hardware.getPackage(), program, hardware, {}, {}};
  builder.model.staticLoopReuse = staticLoopReuse;
  if (failed(builder.run()))
    return failure();
  return std::move(builder.model);
}

} // namespace acir::gfir_to_cpp
