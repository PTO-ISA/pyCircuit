#include "PythonImportRecords.h"
#include "ExecutionProjection.h"
#include "LiteralPayloadWires.h"
#include "Dialect/ACIR/ACIRSourceContracts.h"
#include "Dialect/ACIR/HardwareGrantProof.h"
#include "Dialect/ACIR/SourceProvenance.h"
#include "SourceDeclarationContext.h"
#include "SourceRuleWrites.h"

#include "FixedUnsignedDivRemLowering.h"
#include "NumericLowering.h"
#include "PythonImportCaseSyntax.h"
#include "PythonImportContext.h"
#include "PythonImportEnumSyntax.h"
#include "TableQueryLowering.h"
#include "mlir/IR/Builders.h"
#include "mlir/IR/Diagnostics.h"
#include "mlir/IR/IRMapping.h"
#include "mlir/IR/SymbolTable.h"
#include "mlir/Interfaces/SideEffectInterfaces.h"
#include "mlir/IR/Verifier.h"
#include "mlir/Pass/Pass.h"
#include "pycircuit/Dialect/ACIR/ACIRDialect.h"
#include "pycircuit/Dialect/ACIR/ACIROps.h"
#include "pycircuit/Dialect/ACIR/HardwareAnalysis.h"
#include "pycircuit/Dialect/SAC/SACOps.h"
#include "pycircuit/Transforms/SourceControlFlow.h"
#include "pycircuit/Dialect/ACIR/SourceMethodAnalysis.h"
#include "pycircuit/Dialect/ACIR/SourceIdentifier.h"
#include "pycircuit/Dialect/ACIR/SourceHelperAnalysis.h"
#include "mlir/Dialect/Func/IR/FuncOps.h"
#include "mlir/Dialect/Arith/IR/Arith.h"
#include "mlir/Dialect/SCF/IR/SCF.h"
#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/DenseSet.h"
#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/ScopeExit.h"
#include "llvm/ADT/StringMap.h"
#include "llvm/ADT/StringSet.h"
#include "llvm/Support/MathExtras.h"

#include <limits>
#include <memory>
#include <variant>

using namespace mlir;

namespace acir::compiler::detail {
namespace {

Operation *sourceHardwareOwner(Operation *operation) {
  for (auto *owner = operation; owner; owner = owner->getParentOp())
    if (isa<ac::ModuleOp, sac::ModuleOp, func::FuncOp>(owner))
      return owner;
  return nullptr;
}

struct Parameter {
  std::string name;
  AstNode node;
  std::optional<AstNode> value;
};
struct Port {
  std::string name;
  Type type;
  AstNode node;
  std::optional<ac::detail::ValueKind> sourceKind;
  bool fixedBits = false;
};
enum class ReturnShape { Mapping, Struct, Tuple, None };
enum class SourceIndexAdmission { Proved, Deferred };
struct ModuleDecl {
  AstNode node;
  DictionaryAttr executionModel;
  FlatSymbolRefAttr symbol;
  SmallVector<Parameter> parameters;
  ArrayAttr references;
  SmallVector<Port> inputs, outputs;
  FunctionType type;
  bool persistent = false;
  bool queueDomain = false;
  SmallVector<NamedAttribute> sourceCallAttrs;
  bool behavioral = false;
  bool needsDomain = false;
  bool system = false;
  DictionaryAttr systemSamples;
  bool methodOwner = false;
  bool transactionEffects = false;
  size_t sourceInputCount = 0;
  ReturnShape returnShape = ReturnShape::Mapping;
};
enum class NestedRulePhase { Future, Data, Declared };
struct NestedRuleBinding {
  AstNode declaration;
  NestedRulePhase phase = NestedRulePhase::Future;
  bool registered = false;
  bool protectedOuterRule = false;
  SmallVector<Value> results;
  ReturnShape returnShape = ReturnShape::None;
};
struct NestedRuleScope {
  ModuleDecl *owner;
  llvm::DenseMap<StringAttr, NestedRuleBinding> bindings;
};
struct SourceCallableDecl {
  AstNode declaration;
  CapturedCallableSyntax syntax;
  SmallVector<Port> inputs;
  SmallVector<Type> results;
  SmallVector<Port> resultContracts;
  ReturnShape returnShape = ReturnShape::Struct;
  llvm::StringMap<std::string> stateFormals;
  llvm::StringSet<> assignedFormals;
  FunctionType type;
  bool inferredSignature = false;
  bool inferResults = false;
  bool lexical = true;
  bool privateSpecialization = false;
  bool autonomous = false;
  SmallVector<Value> actualFacts;
  SmallVector<DictionaryAttr> specializationAncestry;
};
struct CallableDecl {
  FlatSymbolRefAttr symbol;
  DictionaryAttr signature;
  SmallVector<Attribute> parameters, typeArguments;
  SmallVector<Port> inputs;
  SmallVector<Port> results;
  ReturnShape returnShape = ReturnShape::Struct;
  bool needsDomain = false;
};
struct StateOwner {
  std::string name;
  Type type;
  Value init;
  Operation *op;
  AstNode node;
};
enum class BindingCategory { Module, Struct, Enum, Constant, Helper, Marker, Namespace, Other };
struct Import {
  FlatSymbolRefAttr symbol;
  Operation *declaration = nullptr;
  AstNode site;
  DictionaryAttr provider;
  std::string remote;
  bool builtin = false;
  BindingCategory category = BindingCategory::Module;
  std::string importedModule;
};
// A source selector only. It has no allocation, ports, result or runtime value.
struct StaticInstanceReference {
  FlatSymbolRefAttr expectedModule;
  uint64_t ancestorDepth = 0;
  SmallVector<StringAttr> childNames;
  AstNode declaration;
};
struct Instance {
  std::string name;
  AstNode node;
  FlatSymbolRefAttr callee;
  Operation *declaration = nullptr;
  SmallVector<Attribute> parameters;
  SmallVector<Attribute> typeArguments;
  SmallVector<Port> inputs, outputs;
  Operation *op = nullptr;
  bool bound = false;
  bool valueHandle = false;
  std::string reference;
  ReturnShape returnShape = ReturnShape::Mapping;
  std::optional<unsigned> clockInput, resetInput;
};
struct SourceEffectContext {
  ModuleDecl *module = nullptr;
  SourceCallableDecl *callable = nullptr;
  llvm::StringMap<StateOwner> *states = nullptr;
  llvm::StringMap<Instance *> *instances = nullptr;
  llvm::StringMap<SourceCallableDecl> *methods = nullptr;
  bool guard = false;
  bool pureExpression = false;
  std::function<FailureOr<std::string>(StringRef, const SourceCallableDecl &)> *specialize = nullptr;
};
struct SliceShape {
  Type type;
  ac::StaticExprAttr low;
};
struct FixedCountShape {
  uint64_t width;
  Type resultType;
};
struct DirectCallSite {
  Operation *op;
  bool bound = false;
  std::optional<CallableDecl> callee;
};
struct ForwardCallBinding {
  DictionaryAttr site;
  bool eligible = false;
  unsigned ordinal = 0;
};
enum class IntegerBoundaryMode { Inferred, Representation, Range };
struct BindingBoundary {
  // Fresh boundaries own their descriptor. Environment-copy reservation moves
  // it into immutable shared storage once, before copying the branch maps.
  mutable std::variant<Port, std::shared_ptr<const Port>> descriptor = Port{};
  bool declared = false;
  IntegerBoundaryMode integerMode = IntegerBoundaryMode::Range;
  BindingBoundary() = default;
  BindingBoundary(Port contract, bool declared = false,
                  IntegerBoundaryMode mode = IntegerBoundaryMode::Range)
      : descriptor(std::move(contract)), declared(declared), integerMode(mode) {}
  const Port &contract() const {
    if (auto *owned = std::get_if<Port>(&descriptor)) return *owned;
    return *std::get<std::shared_ptr<const Port>>(descriptor);
  }
  bool sharedContract() const {
    return std::holds_alternative<std::shared_ptr<const Port>>(descriptor);
  }
  void shareContract() const {
    if (auto *owned = std::get_if<Port>(&descriptor))
      descriptor = std::make_shared<const Port>(std::move(*owned));
  }
  // Only immediate construction sites rename a fresh descriptor. No branch
  // can mutate a declaration inherited through shared storage.
  Port &unsharedContract() { return std::get<Port>(descriptor); }
};
struct BoundRuleFormal {
  std::string name;
  Value value;
  BindingBoundary boundary;
};
struct SourceWalkSummary {
  uint64_t nodes = 0, depth = 0;
};
struct ValueHelperDecl {
  AstNode node;
  FlatSymbolRefAttr symbol, lexicalOwner;
  func::FuncOp function;
  SmallVector<Port> inputs, results;
  SmallVector<std::pair<std::string, Value>> captures;
  unsigned state = 0;
  llvm::StringSet<> localNames;
};
bool pureCheckedAdd(uint64_t &value, uint64_t amount) {
  if (amount > std::numeric_limits<uint64_t>::max() - value)
    return false;
  value += amount;
  return true;
}
bool pureCheckedProduct(uint64_t a, uint64_t c, uint64_t &result) {
  if (c && a > std::numeric_limits<uint64_t>::max() / c)
    return false;
  result = a * c;
  return true;
}
// Slots are planned before lowering and never resized during assignments.
struct AddressWitness {
  size_t ownerIndex, pathIndex;
  std::string formal;
  AstNode assignment, occurrence;
  Type maskType;
  Value index, mask;
};
struct OwnerProposal {
  size_t ownerIndex;
  Value next, enable;
  const SourceOwnerWrite *write;
  const SourceRuleCallPlan *callPlan;
  SmallVector<AddressWitness, 0> domains;
};
struct BranchEnvironment {
  llvm::StringMap<Value> values;
  llvm::StringMap<Value> writes;
  llvm::StringMap<BindingBoundary> boundaries;
  Value ambient, continuation;
};
// These are existing admission policies, not interchangeable source profiles.
// Ordinary locals retain an inferred boundary and contextualize subsequent
// RHS expressions; straight-line transaction assignments only declare boundaries
// for annotations (branch entry separately seeds inferred capture boundaries).
enum class LocalBindingPolicy { Ordinary, Transaction };
struct PreparedLocalBinding {
  StringRef name;
  std::optional<BindingBoundary> boundary;
};
struct LocalAssignmentBinding {
  PreparedLocalBinding destination;
  std::optional<Type> expected;
};
// A typed source access, not a second expression IR. Resolution never evaluates
// an index. Its SSA and parent snapshot are filled only at the caller's original
// evaluation point, and then reused for reconstruction and write selectors.
struct TypedAccessStep {
  DictionaryAttr node;
  size_t depth;
  Type parentType, type;
  DictionaryAttr field;
  Value index, parent;
};
struct TypedAccessPath {
  // All sites share the target path followed by zero or more `value` steps.
  // Keep one reserved source cursor; accessSite references are transient.
  AstNode cursor;
  DictionaryAttr root;
  size_t baseDepth;
  Type rootType;
  SmallVector<TypedAccessStep, 2> steps;
  StringRef name() const { return AstNode{root, {}}.string("id"); }
};
// Borrowed only while lowering an ordinary Module statement. Declarations and
// callable registration remain owned by the surrounding Module dispatcher.
struct ModuleStatementContext {
  llvm::StringMap<Instance *> &instances;
  const llvm::StringMap<Value> &values;
  const llvm::StringSet<> &protectedNames;
  llvm::StringSet<> &assignedNames;
};
struct BranchStatementContext {
  FlatSymbolRefAttr symbol;
  llvm::StringMap<Instance *> &instances;
  ModuleStatementContext *module = nullptr;
  SourceEffectContext *effects = nullptr;
};

// One entry of the rule result suffix that a source instrumentation site
// contributes. A source assertion contributes exactly one entry; a source
// observation contributes one entry per hardware value operand, or a single
// value-less placeholder entry when a `log` carries only literal items. The
// publisher rebuilds one `ac.observe` per consecutive run of entries that share
// the same source site.
struct SourceCheckCapture {
  AstNode statement;
  Value condition, path;
  StringAttr message;
  // Non-null only for a source observation. `observationKind` is `log` or
  // `report`, `observationSpec` is the same closed static spec the pure-module
  // instrumentation pass emits, and `observationRule` is the rule definition
  // that carries the site so the two paths derive the same observation
  // identity.
  StringAttr observationKind;
  DictionaryAttr observationSpec;
  AstNode observationRule;
  unsigned observationValues = 0;
  bool observationCarriesValue = false;
};
struct RuleEvaluation {
  SmallVector<AddressWitness, 0> domains;
  SmallVector<SourceCheckCapture> checks;
  // Source observations a structural rule body deferred to the module-level
  // instrumentation pass. That pass must publish every recorded site, because
  // docs/reference/language.md:842 forbids silently dropping a source
  // observation. The entry is an (rule definition, statement) pair.
  SmallVector<std::pair<AstNode, AstNode>, 0> deferredObservations;
  // Number of leading `checks` entries that belong to source observations.
  // Source assertion obligations must occupy the trailing results of the rule
  // suffix, because `HardwareSourceChecks.cpp` locates them from the end of the
  // result list, so observation entries are kept in front of them.
  unsigned observationEntries = 0;
  llvm::StringMap<Instance *> *instances = nullptr;
  llvm::StringMap<SmallVector<Value>> *outputs = nullptr;
  Instance *target = nullptr;
  AstNode binding;
  SmallVector<Value> bindingValues;
  SmallVector<Instance *> structuralTargets;
  unsigned nextStructuralTarget = 0;
  bool structural = false;
};
struct ClosedSourceConstant {
  Attribute value;
};
struct SourceChoice {
  Value value;
  std::optional<ClosedSourceConstant> constant;
};
// Private importer facts for a scalar join. Preparation emits only each arm's
// representation conversions; the owner decides whether to select or yield.
struct PreparedScalarJoin {
  Value whenTrue, whenFalse;
  ac::BitsType resultType;
  std::optional<ac::detail::ValueKind> sourceKind;
  std::optional<IntegerInterval> interval;
  Attribute closedSourceConstant;
  bool fixedBits = false, mathematical = false;
  std::optional<BindingBoundary> resultBoundary;
  Value refinementTrue, refinementFalse;
};
struct PreparedNominalJoin {
  Value whenTrue, whenFalse;
  Type resultType;
  std::optional<BindingBoundary> resultBoundary;
};
using PreparedBranchJoin = std::variant<PreparedScalarJoin, PreparedNominalJoin>;
struct EnumMemberRef {
  ac::EnumType type;
  StringAttr member;
};

// A canonical key view borrowed from existing literal/member authorities.
struct MatchPatternKey {
  AstNode site;
  Attribute value;
  ac::EnumType enumeration;
};

bool sameSourceSite(const AstNode &a, const AstNode &c) {
  return a.value == c.value && a.path.size() == c.path.size() &&
         llvm::all_of(llvm::zip(a.path, c.path), [](const auto &steps) {
           return std::get<0>(steps).field == std::get<1>(steps).field &&
                  std::get<0>(steps).index == std::get<1>(steps).index;
         });
}

Operation *createOp(OpBuilder &b, Location loc, StringRef name,
                    ValueRange operands, TypeRange results,
                    ArrayRef<NamedAttribute> attrs, unsigned regions = 0) {
  OperationState state(loc, name);
  state.addOperands(operands);
  state.addTypes(results);
  state.addAttributes(attrs);
  while (regions--)
    state.addRegion();
  return b.create(state);
}

bool docstring(const AstNode &node) {
  AstNode value = node.kind() == "Expr" ? node.child("value") : AstNode();
  return value.kind() == "Constant" && isa<StringAttr>(value.get("value"));
}

bool containsSourceWhile(const AstNode &node) {
  if (node.kind() == "FunctionDef" || node.kind() == "Lambda")
    return false;
  if (node.kind() == "While")
    return true;
  for (NamedAttribute field : node.fields()) {
    if (auto child = dyn_cast<DictionaryAttr>(field.getValue())) {
      if (child.getAs<StringAttr>("kind") &&
          containsSourceWhile(node.child(field.getName().getValue())))
        return true;
    } else if (auto children = dyn_cast<ArrayAttr>(field.getValue()))
      for (size_t index = 0; index < children.size(); ++index)
        if (auto child = dyn_cast<DictionaryAttr>(children[index]);
            child && child.getAs<StringAttr>("kind") &&
            containsSourceWhile(node.item(field.getName().getValue(), index)))
          return true;
  }
  return false;
}

std::string moduleName(DictionaryAttr owner) {
  std::string result = owner.getAs<StringAttr>("package").getValue().str();
  StringRef path = owner.getAs<StringAttr>("path").getValue();
  if (path.ends_with(".py"))
    path = path.drop_back(3);
  SmallVector<StringRef> parts;
  path.split(parts, '/');
  if (!parts.empty() && parts.back() == "__init__")
    parts.pop_back();
  for (StringRef part : parts) {
    if (!result.empty())
      result.push_back('.');
    result.append(part);
  }
  return result;
}

OwningOpRef<ModuleOp> unit(MLIRContext *ctx, Location loc, DictionaryAttr owner,
                           StringRef kind, ArrayAttr interfaces) {
  OwningOpRef<ModuleOp> result(ModuleOp::create(loc));
  result->getOperation()->setAttr("ac.source_owner", owner);
  result->getOperation()->setAttr("ac.unit_kind", StringAttr::get(ctx, kind));
  result->getOperation()->setAttr("ac.stage", StringAttr::get(ctx, "source"));
  result->getOperation()->setAttr("ac.interfaces", interfaces);
  return result;
}

#include "PythonImportGrantProof.inc"

struct LoopAdmissionSummary {
  uint64_t nodes = 0;
};
struct LoopStatementEnvelope {
  TableQueryCharge reservation;
  uint64_t operations = 0, arguments = 0, values = 0, operands = 4;
  uint64_t precision = 1, words = 1, factWords = 1;
  uint64_t nodes = 0, declarations = 0, maps = 0, patternBytes = 0;
};
struct LoopResourceShape {
  Type type;
  uint64_t precision = 1, words = 1, declarations = 0, fields = 0;
};
struct LoopLoweringContext {
  AstNode statement;
  LoopAdmissionSummary *admission = nullptr;
  uint64_t iteration = 0;
  llvm::DenseSet<Operation *> helperOwned;
  Value induction;
  LoopLoweringContext *parent = nullptr;
};

class Importer final : public SourceDeclarationContext::Implementation {
public:
  Importer(const CapturedSource &source, DictionaryAttr owner,
           const SourceHeaderRegistry &headers,
           const SourceRuleWritesAnalysis &ruleWrites,
           std::function<InFlightDiagnostic()> error,
           bool structuredSource = false)
      : source(source), owner(owner), headers(headers), ruleWrites(ruleWrites),
        structuredSource(structuredSource),
        error([this, error = std::move(error)] {
          diagnosticFailed = true;
          return error();
        }),
        b(owner.getContext()), prefix(moduleName(owner)) {}
  LogicalResult prepare() override;
  FailureOr<OwningOpRef<ModuleOp>> lower() override;
  ArrayRef<MemoryCallPlan> memoryCalls() const override { return memoryPlans; }
  ArrayRef<ModuleDomainPlan> moduleDomains() const override {
    return domainPlans;
  }

private:
  struct HelperScope;
  DictionaryAttr sourceOccurrence(OpBuilder &at, FlatSymbolRefAttr symbol,
                                  const AstNode &node) {
    return occurrence(at, symbol, node, activeSourceExpansion);
  }
  void recordSourceSite(StringRef operation, FlatSymbolRefAttr definition,
                        const AstNode &node, StringAttr anchor = {}) {
    authoredSites.push_back({b.getStringAttr(operation),
                             sourceOccurrence(b, definition, node),
                             node.location(b.getContext(), source.path),
                             anchor});
  }
  LogicalResult preflightForCapabilities(const AstNode &statement,
                                         LoopAdmissionSummary &summary);
  LogicalResult chargeLoopDescriptorWork(const AstNode &site, StringRef phase,
                                         uint64_t amount = 1);
  LogicalResult prepayLoopAnalysis(const AstNode &site);
  FailureOr<uint64_t> loopStorageWords(Type type,
                                       ac::HardwareAnalysis &analysis,
                                       const AstNode &site);
  FailureOr<LoopResourceShape>
  loopTypeShape(Type type, const AstNode &site,
                ac::HardwareAnalysis *sharedAnalysis = nullptr);
  FailureOr<LoopResourceShape> describeLoopExpression(
      const AstNode &node, const BranchEnvironment &environment,
      FlatSymbolRefAttr symbol, LoopStatementEnvelope &envelope,
      std::optional<Type> expected = std::nullopt);
  FailureOr<LoopStatementEnvelope>
  reserveLoopStatement(const AstNode &statement,
                       const BranchEnvironment &environment,
                       FlatSymbolRefAttr symbol, StringRef phase);
  FailureOr<LoopStatementEnvelope>
  reserveLoopJoin(const AstNode &statement, const BranchEnvironment &incoming,
                  const BranchEnvironment &yes, const BranchEnvironment &no);
  LogicalResult reserveSourceEnvironmentCopies(
      const AstNode &site, const BranchEnvironment &incoming,
      const BranchEnvironment *yes = nullptr,
      const BranchEnvironment *no = nullptr, unsigned branchCopies = 2);
  LogicalResult payLoopEnvelope(LoopStatementEnvelope &envelope,
                                const AstNode &site, StringRef phase);
  LogicalResult auditLoopStatement(Block &block, Operation *previous,
                                   const LoopStatementEnvelope &envelope,
                                   const AstNode &site, StringRef phase);
  LogicalResult lowerLiteralFor(const AstNode &statement, OpBuilder &at,
                                FlatSymbolRefAttr symbol,
                                BranchEnvironment &environment,
                                llvm::StringSet<> &owners);
  LogicalResult loopStatements(const AstNode &parent, StringRef field,
                               OpBuilder &at, FlatSymbolRefAttr symbol,
                               BranchEnvironment &environment,
                               llvm::StringSet<> &owners);
  LogicalResult pushHelperFrame(const AstNode &call, const AstNode &declaration,
                                FlatSymbolRefAttr symbol, FlatSymbolRefAttr callee);
  LogicalResult scanImports();
  LogicalResult scanConstants();
  DictionaryAttr literalConstantValue(ac::ConstantOp declaration) const;
  DictionaryAttr sourceConstant(const AstNode &node) const;
  LogicalResult scanNominals();
  LogicalResult stageImports();
  LogicalResult stageEnums();
  bool lexicallyShadowed(const AstNode &node, StringRef name) const;
  std::optional<Import> lookupBinding(const AstNode &node) const;
  std::optional<ResolvedSourceBinding>
  resolveBinding(const AstNode &node) const;
  bool nominalAnnotation(const AstNode &node) const;
  FailureOr<std::optional<EnumMemberRef>>
  resolveEnumMember(const AstNode &node) const;
  FailureOr<Value> enumToBits(Value value, const AstNode &node, OpBuilder &at,
                              FlatSymbolRefAttr symbol);
  FailureOr<SmallVector<Value>>
  enumFromBits(const AstNode &call, OpBuilder &at, FlatSymbolRefAttr symbol,
               llvm::StringMap<Value> &values,
               llvm::StringMap<Instance *> &instances,
               llvm::StringMap<SmallVector<Value>> *captures = nullptr);
  LogicalResult scanModules();
  LogicalResult scanSourceCallables();
  LogicalResult scanStaticInstanceReferences();
  llvm::StringMap<llvm::StringMap<StaticInstanceReference>> staticInstanceReferences;
  llvm::DenseSet<DictionaryAttr> staticReferenceAssignments;
  bool intrinsic(const AstNode &node, StringRef name) const;
  FailureOr<StringRef> fourStatePattern(const AstNode &node);
  bool fixedAnnotation(const AstNode &node) const;
  bool hasDecorator(const AstNode &node, StringRef name) const;
  LogicalResult scanStructs();
  LogicalResult validateDefaults();
  bool staticInitializer(const AstNode &node) const;
  FailureOr<Value>
  constructStruct(const AstNode &node, OpBuilder &at, FlatSymbolRefAttr symbol,
                  llvm::StringMap<Value> &values,
                  llvm::StringMap<Instance *> &instances,
                  std::optional<Type> expected,
                  llvm::StringMap<SmallVector<Value>> *captures);
  FailureOr<Value> replaceField(Value value, StringRef field, Value replacement,
                                const AstNode &node, OpBuilder &at,
                                FlatSymbolRefAttr symbol, bool preserveProjectionWitnesses);
  StringRef assignmentRoot(const AstNode &target) const;
  AstNode indexedFieldTarget(const AstNode &target) const;
  bool plainAccessPath(const AstNode &node) const;
  FailureOr<DictionaryAttr> accessField(Type type, StringRef name);
  FailureOr<TypedAccessPath> resolveAccessPath(const AstNode &target,
                                             Type rootType,
                                             FlatSymbolRefAttr symbol);
  FailureOr<const AstNode *> accessSite(TypedAccessPath &path, size_t depth);
  FailureOr<Value> readAccessField(Value base, DictionaryAttr field,
                                   const AstNode &site, OpBuilder &at);
  FailureOr<Value> readAccessIndex(Value base, Value index, const AstNode &site,
                                   OpBuilder &at, FlatSymbolRefAttr symbol);
  FailureOr<Value> readAccessPath(
      TypedAccessPath &path, OpBuilder &at, FlatSymbolRefAttr symbol,
      llvm::StringMap<Value> &values, llvm::StringMap<Instance *> &instances,
      llvm::StringMap<SmallVector<Value>> *captures = nullptr,
      size_t length = std::numeric_limits<size_t>::max());
  LogicalResult bindAccessIndex(
      TypedAccessPath &path, TypedAccessStep &step, OpBuilder &at, FlatSymbolRefAttr symbol,
      llvm::StringMap<Value> &values, llvm::StringMap<Instance *> &instances,
      llvm::StringMap<SmallVector<Value>> *captures = nullptr);
  FailureOr<ArrayAttr> accessSelectors(const TypedAccessPath &path, OpBuilder &at);
  LogicalResult validateAssignmentRoot(const AstNode &target,
                                       const AstNode &node, OpBuilder &at);
  FailureOr<LocalAssignmentBinding> prepareLocalAssignment(
      const AstNode &statement, const BranchEnvironment &environment,
      FlatSymbolRefAttr symbol, LocalBindingPolicy policy);
  LogicalResult bindLocalValues(
      ArrayRef<PreparedLocalBinding> destinations, ValueRange results,
      const AstNode &node, OpBuilder &at, FlatSymbolRefAttr symbol,
      llvm::StringMap<Value> &values,
      llvm::StringMap<BindingBoundary> *boundaries = nullptr,
      bool noteDataBindings = true);
  LogicalResult lowerLocalAssignment(
      const AstNode &statement, OpBuilder &at, FlatSymbolRefAttr symbol,
      BranchEnvironment &environment,
      llvm::StringMap<Instance *> &instances, LocalBindingPolicy policy);
  LogicalResult
  updateAssignment(TypedAccessPath &path, Value value, const AstNode &node,
                   OpBuilder &at, FlatSymbolRefAttr symbol,
                   llvm::StringMap<Value> &values,
                   SmallVectorImpl<Value> *boundIndices = nullptr,
                   bool preserveProjectionWitnesses = false);
  FailureOr<std::optional<SmallVector<StringRef, 2>>>
  fixedResultTargets(const AstNode &assignment);
  StringRef fixedResultCall(const AstNode &node) const;
  FailureOr<bool> bindFixedResults(const AstNode &assignment, OpBuilder &at,
                                   FlatSymbolRefAttr symbol,
                                   llvm::StringMap<Value> &values,
                                   llvm::StringMap<Instance *> &instances,
                                   llvm::StringMap<BindingBoundary> *boundaries,
                                   const llvm::StringSet<> &forbidden,
                                   bool immutable);
  FailureOr<SmallVector<Value>>
  tableQueryResults(const AstNode &call, OpBuilder &at,
                    FlatSymbolRefAttr symbol, llvm::StringMap<Value> &values,
                    llvm::StringMap<Instance *> &instances);
  FailureOr<Value> tableValueCall(const AstNode &call, OpBuilder &at,
                                  FlatSymbolRefAttr symbol,
                                  llvm::StringMap<Value> &values,
                                  llvm::StringMap<Instance *> &instances);
  LogicalResult preflightQueryCallback(const AstNode &callback,
                                       const llvm::StringMap<Value> &values,
                                       SmallVectorImpl<StringRef> &captures,
                                       size_t arity = 1,
                                       bool mapAggregates = false,
                                       SmallVectorImpl<AstNode> *captureSites = nullptr);
  Instance *queueInstance(Instance *instance) const;
  FailureOr<std::optional<Value>> queueRawExpression(
      const AstNode &node, OpBuilder &at, FlatSymbolRefAttr symbol,
      llvm::StringMap<Value> &values,
      llvm::StringMap<Instance *> &instances);
  FailureOr<std::optional<Type>> queueExpressionType(
      const AstNode &node, FlatSymbolRefAttr symbol,
      llvm::StringMap<Value> &values,
      llvm::StringMap<Instance *> &instances);
  bool queueCall(const AstNode &node) const;
  bool moduleCall(const AstNode &node) const;
  bool methodOwner(const AstNode &function) const;
  FailureOr<SmallVector<StringRef, 3>>
  queueTargets(const AstNode &assignment) const;
  LogicalResult declareQueue(const AstNode &assignment, ModuleDecl &decl,
                             OpBuilder &at, StringRef instanceName);
  FailureOr<bool> bindQueueResults(const AstNode &assignment, OpBuilder &at,
                                   FlatSymbolRefAttr symbol,
                                   llvm::StringMap<Value> &values,
                                   llvm::StringMap<Instance *> &instances,
                                   SmallVectorImpl<Instance> &instanceStorage);
  FailureOr<CallableDecl> callable(const AstNode &function);
  FailureOr<CallableDecl> resolveModuleCall(const AstNode &call,
                                           FlatSymbolRefAttr parent);
  FailureOr<DictionaryAttr> sourceConstraint(const Port &port);
  Port sourceCallPort(DictionaryAttr constraint, StringRef name,
                      const AstNode &callSite) const;
  Port structFieldPort(DictionaryAttr field, const AstNode &site) const;
  void rememberStructField(Value value, DictionaryAttr field,
                           const AstNode &site);
  FailureOr<Value> structFieldZero(DictionaryAttr field, const AstNode &site,
                                    OpBuilder &at, FlatSymbolRefAttr symbol);
  LogicalResult serializeSourceCall(ModuleDecl &decl);
  LogicalResult inferModuleGraph();
  StringRef memoryReference(const AstNode &node) const;
  StringRef memoryKind(const AstNode &call) const;
  LogicalResult prepareMemoryBindings();
  const MemoryCallPlan *memoryPlan(const AstNode &call,
                                   FlatSymbolRefAttr symbol);
  LogicalResult bindMemoryInputs(const MemoryCallPlan &plan,
                                 Operation *instance, OpBuilder &at,
                                 FlatSymbolRefAttr symbol,
                                 llvm::StringMap<Value> &values,
                                 llvm::StringMap<Instance *> &instances);
  FailureOr<bool> bindMemoryResults(const AstNode &statement, OpBuilder &at,
                                    FlatSymbolRefAttr symbol,
                                    llvm::StringMap<Value> &values,
                                    llvm::StringMap<Instance *> &instances,
                                    SmallVectorImpl<Instance> &instanceStorage);
  Instance *memoryInstance(Instance *instance) const;
  FailureOr<SmallVector<Value>> memoryMethodCall(
      const AstNode &node, Instance &receiver, OpBuilder &at,
      FlatSymbolRefAttr symbol, llvm::StringMap<Value> &values,
      llvm::StringMap<Instance *> &instances, std::optional<bool> tupleCall);
  llvm::StringMap<unsigned> sourceNameWrites(const AstNode &module) const;
  LogicalResult predeclareDirectCalls(ModuleDecl &decl, OpBuilder &at);
  FailureOr<Value> forwardModuleValue(StringRef name, FlatSymbolRefAttr symbol);
  LogicalResult readReturnContract(ModuleDecl &result, const AstNode &returns,
                                   llvm::StringSet<> &seen,
                                   bool allowScalar = false);
  FailureOr<SmallVector<Value>> bindCallableArguments(
      const AstNode &call, ArrayRef<Port> inputs, OpBuilder &at,
      FlatSymbolRefAttr symbol, llvm::StringMap<Value> &values,
      llvm::StringMap<Instance *> &instances,
      ArrayRef<unsigned> deferredReferences = {});
  LogicalResult bindCallableResults(
      const AstNode &assignment, ValueRange results, OpBuilder &at,
      FlatSymbolRefAttr symbol, llvm::StringMap<Value> &values,
      llvm::StringMap<Instance *> &instances,
      const llvm::StringSet<> &forbidden,
      llvm::StringMap<BindingBoundary> *boundaries = nullptr);
  FailureOr<SmallVector<StringRef>> moduleResultTargets(
      const AstNode &assignment, size_t arity);
  FailureOr<bool> bindModuleResults(
      const AstNode &assignment, OpBuilder &at, FlatSymbolRefAttr symbol,
      llvm::StringMap<Value> &values, llvm::StringMap<Instance *> &instances,
      const llvm::StringSet<> &forbidden);
  FailureOr<SmallVector<Value>> directModuleResults(
      const AstNode &call, OpBuilder &at, FlatSymbolRefAttr symbol,
      llvm::StringMap<Value> &values, llvm::StringMap<Instance *> &instances);
  LogicalResult registerDirectModuleHandle(
      StringRef name, const AstNode &assignment, const CallableDecl &contract,
      OpBuilder &at, FlatSymbolRefAttr symbol,
      SmallVectorImpl<Instance> &storage,
      llvm::StringMap<Instance *> &instances);
  FailureOr<Value> directModuleCall(const AstNode &call, OpBuilder &at,
                                    FlatSymbolRefAttr symbol,
                                    llvm::StringMap<Value> &values,
                                    llvm::StringMap<Instance *> &instances);
  FailureOr<SmallVector<Value>>
  lowerReturn(const ModuleDecl &decl, const AstNode &node, OpBuilder &at,
              llvm::StringMap<Value> &values,
              llvm::StringMap<Instance *> &instances);
  LogicalResult validateRuleParameters(const AstNode &rule);
  LogicalResult validateRuleFormalName(const AstNode &formal,
                                       ArrayRef<std::string> boundNames);
  FailureOr<BoundRuleFormal> bindRuleFormal(const AstNode &formal,
                                            const AstNode &actual, Value value,
                                            BindingBoundary binding,
                                            bool ownerActual, OpBuilder &at,
                                            FlatSymbolRefAttr symbol);
  LogicalResult chargeSourceWalk(const AstNode &node, SourceWalkSummary &summary,
                                bool expressionNode = true);
  LogicalResult scanValueHelpers();
  LogicalResult declareValueHelper(const AstNode &node, FlatSymbolRefAttr lexicalOwner,
                                  const llvm::StringMap<Value> &values);
  FailureOr<ValueHelperDecl *> resolveValueHelper(const AstNode &function,
                                                 FlatSymbolRefAttr ownerSymbol,
                                                 const llvm::StringMap<Value> *values = nullptr);
  LogicalResult lowerValueHelper(ValueHelperDecl &helper);
  LogicalResult preflightValueHelper(const AstNode &node,
                                    llvm::StringSet<> &freeNames,
                                    llvm::StringSet<> &localNames);
  FailureOr<SmallVector<Value>> valueHelperCall(const AstNode &call, OpBuilder &at,
                                 FlatSymbolRefAttr symbol,
                                 llvm::StringMap<Value> &values,
                                 llvm::StringMap<Instance *> &instances);
  FailureOr<SmallVector<Value>> instantiateValueHelper(ValueHelperDecl &helper,
                                      ValueRange inputs, const AstNode &call,
                                      OpBuilder &at, FlatSymbolRefAttr symbol,
                                      bool forceInline = false);
  FailureOr<Value> exactHelperValue(Value value, Type target, const AstNode &node,
                                    OpBuilder &at, FlatSymbolRefAttr symbol);
  FailureOr<TableQueryCharge> valueHelperCost(func::FuncOp helper,
                                             bool preserveAllFacts);
  LogicalResult reserveValueHelper(func::FuncOp helper, const AstNode &call,
                                   bool preserveAllFacts);
  Value helperCapture(Value original, Block *block, Location location);
  FailureOr<Value> namedHelperMap(const AstNode &call, const AstNode &name,
                                 ValueRange tables, TableQueryLowering &lowering,
                                 const TableQueryHooks &hooks, OpBuilder &at,
                                 FlatSymbolRefAttr symbol,
                                 const llvm::StringMap<Value> &values);
  FailureOr<SmallVector<Value>>
  behavioralCall(ModuleDecl &decl, const AstNode &call, OpBuilder &at,
                 llvm::StringMap<Value> &values, ArrayRef<StateOwner> states,
                 bool statementCall = false, bool tupleCall = false);
  LogicalResult bindProposals(ArrayRef<StateOwner> states, OpBuilder &at,
                              llvm::StringMap<Value> &values,
                              FlatSymbolRefAttr symbol);
  LogicalResult preflightProposals(const AstNode &module);
  void bindState(const StateOwner &state, Value next, Value en, OpBuilder &at,
                 llvm::StringMap<Value> &values);
  LogicalResult predeclareStructuralInstances(
      ModuleDecl &decl, OpBuilder &at, SmallVectorImpl<Instance> &storage,
      llvm::StringMap<Instance *> &instances);
  LogicalResult emitBehavioral(ModuleDecl &decl);
  LogicalResult emitSourceTransactions(ModuleDecl &decl);
  LogicalResult emitStructuredModule(ModuleDecl &decl);
  FailureOr<std::optional<Value>> sourceEffectExpression(
      const AstNode &node, OpBuilder &at, FlatSymbolRefAttr owner,
      llvm::StringMap<Value> &values,
      llvm::StringMap<Instance *> &instances);
  FailureOr<SmallVector<Value>> sourceMethodCall(
      const AstNode &node, OpBuilder &at, FlatSymbolRefAttr owner,
      llvm::StringMap<Value> &values, llvm::StringMap<Instance *> &instances,
      std::optional<bool> tupleCall = false);
  ac::StaticExprAttr literal(uint64_t value, const AstNode &node,
                             FlatSymbolRefAttr owner);
  ac::StaticExprAttr literal(ac::MathIntAttr value, const AstNode &node,
                             FlatSymbolRefAttr owner);
  Attribute bitsConstantLiteral(ac::MathIntAttr value, const AstNode &node,
                                FlatSymbolRefAttr owner);
  Attribute bitsConstantLiteral(uint64_t value, const AstNode &node,
                                FlatSymbolRefAttr owner);
  Type bits(uint64_t width, const AstNode &node, FlatSymbolRefAttr owner);
  Type internalBits(unsigned width, const AstNode &node, FlatSymbolRefAttr owner);
  FailureOr<Value> constant(Type type, unsigned value, const AstNode &node,
                            OpBuilder &at, FlatSymbolRefAttr owner);
  FailureOr<Value> inactiveCarrier(Type type, const AstNode &node,
                                   OpBuilder &at, FlatSymbolRefAttr owner);
  FailureOr<Value> select(Value guard, Value yes, Value no, const AstNode &node,
                          OpBuilder &at, FlatSymbolRefAttr owner);
  FailureOr<NumericValue> predicateView(Value value, const AstNode &node,
                                        FlatSymbolRefAttr owner);
  FailureOr<SourceChoice> sourceChoice(Value value, const AstNode &node);
  void refineSelectFacts(Value result, Value condition, Value yes, Value no,
                         const AstNode &node, FlatSymbolRefAttr owner);
  FailureOr<PreparedScalarJoin> prepareScalarJoin(
      const NumericValue &condition, SourceChoice yes, SourceChoice no,
      std::optional<BindingBoundary> binding, const AstNode &node,
      OpBuilder &thenAt, OpBuilder &elseAt, FlatSymbolRefAttr ownerSymbol);
  FailureOr<Value> finishScalarJoin(
      Value selected, const PreparedScalarJoin &prepared,
      const NumericValue &condition, const AstNode &node, OpBuilder &after,
      FlatSymbolRefAttr ownerSymbol);
  FailureOr<Type> resolveBranchPayloadType(Type type, OpBuilder &at,
                                           const AstNode &node);
  FailureOr<PreparedNominalJoin> prepareNominalJoin(
      Value yes, Value no, std::optional<BindingBoundary> binding,
      const AstNode &node, OpBuilder &thenAt, OpBuilder &elseAt,
      FlatSymbolRefAttr ownerSymbol);
  FailureOr<Value> finishNominalJoin(Value selected,
      const PreparedNominalJoin &prepared, const AstNode &node,
      OpBuilder &at, FlatSymbolRefAttr ownerSymbol);
  FailureOr<Value> joinSourceValues(const NumericValue &condition,
                                    SourceChoice yes, SourceChoice no,
                                    const AstNode &node, OpBuilder &at,
                                    FlatSymbolRefAttr owner);
  bool hasUnchangedIncomingBinding(StringRef name,
                                   const BranchEnvironment &incoming,
                                   const BranchEnvironment &yes,
                                   const BranchEnvironment &no);
  FailureOr<BranchEnvironment>
  joinBranches(const NumericValue &condition, const BranchEnvironment &incoming,
               const BranchEnvironment &yes, const BranchEnvironment &no,
               const AstNode &node, OpBuilder &at, FlatSymbolRefAttr owner,
               ac::SourceBranchOp sourceBranch = {});
  LogicalResult propagateClosed(Value result, ac::detail::ValueOpcode opcode,
                                ArrayRef<Value> operands, const AstNode &node);
  LogicalResult recordClosed(Value result, Attribute constant,
                             const AstNode &node);
  BindingBoundary inferredBoundary(StringRef name, Value value,
                                   const AstNode &node, bool declared = false);
  BindingBoundary ownerBoundary(const StateOwner &state);
  void rememberState(Value value, const StateOwner &state);
  FailureOr<Value> stateInitializer(
      const Port &contract, const AstNode &initializer, const AstNode &site,
      OpBuilder &at, FlatSymbolRefAttr symbol, llvm::StringMap<Value> &values,
      llvm::StringMap<Instance *> &instances, bool allowCapturedConstants = false);

  bool sameBindingBoundary(const BindingBoundary &a, const BindingBoundary &c);
  bool sameBindingContract(const BindingBoundary &a, const BindingBoundary &c);
  FailureOr<Value> applyBindingBoundary(Value value,
                                        const BindingBoundary &binding,
                                        const AstNode &node, OpBuilder &at,
                                        FlatSymbolRefAttr owner);
  FailureOr<Value> lowerBoundExpression(
      const AstNode &node, const BindingBoundary &binding, OpBuilder &at,
      FlatSymbolRefAttr symbol, llvm::StringMap<Value> &values,
      llvm::StringMap<Instance *> &instances);
  FailureOr<Value> tableUpdate(Value table, Value index, Value replacement,
                               ArrayRef<Attribute> fieldPath,
                               const AstNode &node, OpBuilder &at,
                               FlatSymbolRefAttr owner,
                               std::optional<size_t> domainSlot = std::nullopt);
  FailureOr<std::optional<size_t>> addressDomainSlot(StringRef formal,
                                                     const AstNode &assignment,
                                                     const AstNode &index);
  bool isUnsignedIndex(const NumericValue &index) const;
  FailureOr<SourceIndexAdmission> proveIndex(Value table, Value index, const AstNode &node);
  LogicalResult proveIndexExtent(Value index, uint64_t extent,
                                 const AstNode &node, StringRef indexedKind);
  FailureOr<Value> unsignedBoundary(Value value, Type target,
                                    const AstNode &node, OpBuilder &at,
                                    FlatSymbolRefAttr symbol,
                                    bool allowFixedWidening = true);
  LogicalResult normalizeFixedIntegerPeer(Value &lhs, Value &rhs,
                                          const AstNode &node, OpBuilder &at,
                                          FlatSymbolRefAttr symbol,
                                          bool requireClosed);
  bool isLiveStructuredOrdinal(Value value, const AstNode &site) const;
  FailureOr<Value> fixedUnsignedShift(Value input, const llvm::APSInt &count,
                                      StringRef opcode, const AstNode &node,
                                      OpBuilder &at, FlatSymbolRefAttr symbol);
  FailureOr<Value> fixedUnsignedShift(Value input, Value count,
                                      StringRef opcode, const AstNode &node,
                                      const AstNode &inputSite,
                                      const AstNode &countSite, OpBuilder &at,
                                      FlatSymbolRefAttr symbol);
  FailureOr<Value> compareSourceValues(Value lhs, Value rhs,
                                       StringRef predicate,
                                       const AstNode &leftSite,
                                       const AstNode &rightSite,
                                       const AstNode &site, OpBuilder &at,
                                       FlatSymbolRefAttr owner);
  FailureOr<MatchPatternKey> matchPatternKey(const AstNode &atom);
  FailureOr<Value> materializeMatchKey(const MatchPatternKey &key, Type type,
                                       OpBuilder &at, FlatSymbolRefAttr owner,
                                       bool fixedBits);
  struct PreparedMatch {
    SmallVector<CapturedMatchArmSyntax> arms;
    SmallVector<Value> predicates;
  };
  FailureOr<PreparedMatch> prepareMatch(const AstNode &statement, OpBuilder &at,
                                        FlatSymbolRefAttr owner,
                                        llvm::StringMap<Value> &values,
                                        llvm::StringMap<Instance *> &instances);
  LogicalResult matchStatement(const AstNode &statement, OpBuilder &at,
                               FlatSymbolRefAttr owner,
                               BranchEnvironment &environment,
                               llvm::StringSet<> &owners,
      llvm::function_ref<LogicalResult(const AstNode &, OpBuilder &, BranchEnvironment &)> emitArm = {},
      llvm::StringMap<Instance *> *sourceInstances = nullptr);
  LogicalResult ifStatement(
      const AstNode &statement, OpBuilder &at, BranchEnvironment &environment,
      const BranchStatementContext &context,
      llvm::function_ref<LogicalResult(const AstNode &, StringRef, OpBuilder &,
                                       BranchEnvironment &)> emitArm);
  LogicalResult statements(const AstNode &parent, StringRef field,
                           OpBuilder &at, FlatSymbolRefAttr owner,
                           BranchEnvironment &environment,
                           llvm::StringSet<> &owners, AstNode &returned,
                           size_t begin = 0,
                           size_t end = std::numeric_limits<size_t>::max());
  LogicalResult structuredIfStatement(const AstNode &statement, OpBuilder &at,
                                      FlatSymbolRefAttr symbol,
                                      BranchEnvironment &environment);
  LogicalResult structuredForStatement(const AstNode &statement, OpBuilder &at,
                                       FlatSymbolRefAttr symbol,
                                       BranchEnvironment &environment);
  LogicalResult structuredStatements(const AstNode &parent, StringRef field,
                                     OpBuilder &at, FlatSymbolRefAttr symbol,
                                     BranchEnvironment &environment,
                                     AstNode &returned);
  LogicalResult moduleStatement(const ModuleDecl &decl, size_t ordinal,
                                OpBuilder &at, llvm::StringMap<Value> &values,
                                llvm::StringMap<BindingBoundary> &boundaries,
                                llvm::StringMap<Instance *> &instances,
                                const llvm::StringSet<> &protectedNames);
  LogicalResult validateModuleStatement(const AstNode &statement,
                                        const ModuleStatementContext &context);
  bool isModuleInstanceHandle(Value value) const;
  // Source assertion sites only. A structural rule publishes its observations
  // through the module-level instrumentation pass, so the rule result suffix it
  // reserves must not include them.
  size_t countSourceAssertions(const AstNode &parent, StringRef field);
  // Capture groups the rule result suffix must carry: source assertion sites
  // plus one group per hardware value operand of a rule-body `log`/`report`
  // (or a single value-less group for a purely literal `log`). Both the
  // behavioral rule lowering that reserves the suffix and the walker that fills
  // it must agree, so both derive the count here.
  size_t countSourceChecks(const AstNode &parent, StringRef field);
  // The hardware value operands of one `log`/`report` call in source order.
  // Literal string items stay in the static spec; every other item is a value.
  // Returns false when the call is not a well-formed observation, leaving the
  // diagnostic to the caller that accepts the site.
  bool observationValueItems(const AstNode &call, StringRef intrinsic,
                             SmallVectorImpl<AstNode> &items);
  // Validate one `log`/`report` call and build its closed static spec together
  // with its ordered hardware value operands. Shared by the pure-module
  // instrumentation pass and the behavioral rule-body capture so both accept
  // exactly the same source forms and emit the same diagnostics.
  LogicalResult buildObservation(const AstNode &statement,
                                 SmallVectorImpl<AstNode> &valueItems,
                                 DictionaryAttr &spec, StringRef &intrinsic);
  FailureOr<Value> checkAnd(Value lhs, Value rhs, const AstNode &node,
                            OpBuilder &at, FlatSymbolRefAttr owner);
  FailureOr<Value> checkNot(Value value, const AstNode &node, OpBuilder &at,
                            FlatSymbolRefAttr owner);
  LogicalResult enterCheckBranch(BranchEnvironment &environment, Value demand,
                                 const AstNode &node, OpBuilder &at,
                                 FlatSymbolRefAttr owner);
  FailureOr<StringAttr> sourceAssertMessage(const AstNode &statement);
  LogicalResult captureSourceCheck(const AstNode &statement, OpBuilder &at,
                                   FlatSymbolRefAttr owner,
                                   BranchEnvironment &environment);
  // Capture one rule-body `log`/`report` site onto the rule result suffix. The
  // observation is published as `ac.observe` at module scope by
  // publishSourceChecks once the ordinary behavioral/final rule operation
  // exists, exactly like a source assertion on that path.
  LogicalResult captureRuleObservation(const AstNode &rule,
                                       const AstNode &statement, OpBuilder &at,
                                       FlatSymbolRefAttr owner,
                                       BranchEnvironment &environment);
  FailureOr<Value> lowerObservationValue(
      const AstNode &node, OpBuilder &at, FlatSymbolRefAttr symbol,
      llvm::StringMap<Value> &values,
      llvm::StringMap<Instance *> &instances,
      llvm::StringMap<SmallVector<Value>> *captures = nullptr);
  LogicalResult publishSourceChecks(Operation *rule, RuleEvaluation &evaluation,
                                    OpBuilder &at, FlatSymbolRefAttr owner);
  LogicalResult structuralBinding(const AstNode &call, OpBuilder &at,
                                  FlatSymbolRefAttr owner,
                                  BranchEnvironment &environment);
  FailureOr<bool> moduleInstanceBinding(
      const AstNode &call, OpBuilder &at, FlatSymbolRefAttr owner,
      const llvm::StringMap<Value> &values,
      llvm::StringMap<Instance *> &instances);

  FailureOr<ModuleDecl> signature(const AstNode &node);
  FailureOr<Type> portType(const AstNode &node, FlatSymbolRefAttr owner);
  FailureOr<ac::StaticExprAttr> staticExpr(const AstNode &node,
                                           FlatSymbolRefAttr owner,
                                           const llvm::StringMap<Value> *locals = nullptr,
                                           bool recordSource = true);
  FailureOr<SliceShape> resolveSlice(const AstNode &slice, Type base,
                                     FlatSymbolRefAttr owner);
  bool concatCall(const AstNode &node) const;
  LogicalResult validateConcatCall(const AstNode &node);
  FailureOr<Type> resolveConcatType(const AstNode &node,
                                    ArrayRef<Type> operands,
                                    FlatSymbolRefAttr owner);
  StringRef fixedCountCall(const AstNode &node) const;
  LogicalResult validateFixedCountCall(const AstNode &node, StringRef name);
  FailureOr<FixedCountShape> resolveFixedCountShape(const AstNode &node,
                                                    Type operand,
                                                    FlatSymbolRefAttr owner,
                                                    StringRef name);
  FailureOr<FixedCountShape> resolveFixedInputShape(Value input,
                                                    const AstNode &node,
                                                    FlatSymbolRefAttr owner,
                                                    StringRef name);
  SmallVector<std::pair<uint64_t, Value>, 64>
  lowerFixedMasks(uint64_t width, const AstNode &node, OpBuilder &at,
                  FlatSymbolRefAttr owner);
  Value lowerPopcountValue(Value input, const FixedCountShape &shape,
                           const AstNode &node, OpBuilder &at,
                           FlatSymbolRefAttr owner);
  FailureOr<bool> validateFixedEncodingCall(const AstNode &node,
                                            StringRef name);
  SmallVector<Value> lowerFixedEncodingValue(Value input,
                                             const FixedCountShape &shape,
                                             bool high, bool onehot,
                                             const AstNode &node, OpBuilder &at,
                                             FlatSymbolRefAttr owner);
  FailureOr<SmallVector<Value>>
  fixedEncodingResults(const AstNode &node, OpBuilder &at,
                       FlatSymbolRefAttr owner, llvm::StringMap<Value> &values,
                       llvm::StringMap<Instance *> &instances);
  FailureOr<Value> lowerFixedCount(Value input, const AstNode &node,
                                   OpBuilder &at, FlatSymbolRefAttr owner,
                                   StringRef name);
  LogicalResult emitModule(ModuleDecl &decl);
  FailureOr<DictionaryAttr> moduleSignatureAttrs(const ModuleDecl &target);
  FailureOr<SmallVector<AstNode>> moduleActuals(DictionaryAttr signature,
                                                const AstNode &call);
  FailureOr<ArrayAttr> bindModuleReferences(DictionaryAttr signature,
      const AstNode &call, llvm::StringMap<Instance *> &instances);
  FailureOr<SmallVector<Attribute>> bindParameters(DictionaryAttr calleeAttrs,
                                                 const AstNode &call,
                                                 FlatSymbolRefAttr parent,
                                                 bool directCall = false);
  FailureOr<SmallVector<Attribute>>
  bindTypeArguments(DictionaryAttr calleeAttrs, const AstNode &call,
                    FlatSymbolRefAttr parent);
  FailureOr<Type> substitute(Type type, DictionaryAttr calleeAttrs,
                            ArrayRef<Attribute> actuals,
                            ArrayRef<Attribute> typeActuals);
  Attribute substituteParameterAttribute(Attribute value,
                                         DictionaryAttr calleeAttrs,
                                         ArrayRef<Attribute> actuals,
                                         ArrayRef<Attribute> typeActuals);
  FailureOr<Value>
  expression(const AstNode &node, OpBuilder &at, FlatSymbolRefAttr owner,
             llvm::StringMap<Value> &values,
             llvm::StringMap<Instance *> &instances,
             std::optional<Type> expected = std::nullopt,
             llvm::StringMap<SmallVector<Value>> *captures = nullptr);
  // The test of a branch in a structured ordered body: a pure expression,
  // so a Method, queue or memory call nested in it is refused like one in
  // the ordinary path.
  FailureOr<Value>
  pureTest(const AstNode &node, OpBuilder &at, FlatSymbolRefAttr owner,
           llvm::StringMap<Value> &values, llvm::StringMap<Instance *> &instances);
  FailureOr<Type> expressionType(const AstNode &node,
                                 llvm::StringMap<Value> &values,
                                 llvm::StringMap<Instance *> &instances,
                                 FlatSymbolRefAttr owner,
                                 DictionaryAttr *projectedField = nullptr);
  FailureOr<Value> trueValue(const AstNode &node, OpBuilder &at,
                             FlatSymbolRefAttr owner);
  LogicalResult emitInstrumentation(const ModuleDecl &module,
                                    const AstNode &rule,
                                    const AstNode &statement, unsigned ordinal,
                                    OpBuilder &at,
                                    llvm::StringMap<Value> &moduleValues,
                                    llvm::StringMap<Instance *> &instances);
  DictionaryAttr namespaceSite(const AstNode &node);
  NumericLoweringSite numericSite(const AstNode &node,
                                  FlatSymbolRefAttr ownerSymbol);
  std::optional<ac::detail::ValueKind> annotationKind(const AstNode &node);
  const NumericValue *findValueInfo(Value value) const;
  NumericValue valueInfo(Value value) const;
  void recordValueInfo(NumericValue info);
  void forgetValueInfo(Value value);
  void mapValueFacts(Value original, Value mapped, bool sparse = false);
  void forgetValueFacts(Value value);
  void remember(Value value, std::optional<ac::detail::ValueKind> kind,
                std::optional<IntegerInterval> interval = std::nullopt,
                Attribute closed = {});
  Value captureValue(Block *block, Value original, Location location);
  FailureOr<bool> equivalentBoundaryTypes(Type actual, Type declared,
                                          Operation *site);
  Value boundaryBitsIdentity(Value value, Type target, const AstNode &node,
                             OpBuilder &at, FlatSymbolRefAttr ownerSymbol);
  FailureOr<Value> boundary(Value value, const Port &destination,
                            const AstNode &node, OpBuilder &at,
                            FlatSymbolRefAttr ownerSymbol);
  std::string qualify(StringRef name) const {
    return prefix.empty() ? name.str() : (Twine(prefix) + "." + name).str();
  }

  LogicalResult requireNestedRuleDataVisible(StringRef name, const AstNode &use);
  LogicalResult requireNestedRuleDataTarget(StringRef name, const AstNode &assignment);
  void noteNestedRuleDataBinding(StringRef name);
  LogicalResult noteNestedRuleDeclaration(const AstNode &declaration);
  FailureOr<const SourceRuleCallPlan *> checkedRuleRegistration(
      const AstNode &call, const AstNode &selectedDeclaration);
  LogicalResult noteNestedRuleRegistration(const AstNode &call);
  NestedRuleBinding *nestedRuleBinding(StringRef name);
  FailureOr<SourceDeclarationOrder> nestedRuleOrder(
      const AstNode &use, const AstNode &declaration);
  NestedRuleScope *activeNestedRuleScope = nullptr;

  CapturedSource source;
  DictionaryAttr owner;
  const SourceHeaderRegistry &headers;
  const SourceRuleWritesAnalysis &ruleWrites;
  bool structuredSource = false;
  // Set while a structured ordered body is lowered: a Call nested in any
  // expression of that body is a Method, queue or memory access, and this
  // resolver lowers it. Null elsewhere, where Calls keep their ordinary
  // meaning.
  std::function<FailureOr<std::optional<SmallVector<Value>>>(
      const AstNode &, OpBuilder &, llvm::StringMap<Value> &)>
      structuredCallResolver;
  bool diagnosticFailed = false;
  std::function<InFlightDiagnostic()> error;
  OpBuilder b;
  std::string prefix;
  OwningOpRef<ModuleOp> body;
  llvm::StringMap<Import> names;
  llvm::StringSet<> helperOwnerBindings;
  llvm::StringMap<AstNode> structs, behavioralRules;
  llvm::StringMap<llvm::StringMap<SourceCallableDecl>> sourceMethods;
  llvm::StringMap<llvm::StringMap<SourceCallableDecl>> sourceRules;
  llvm::StringMap<std::string> sourceRuleSpecializations;
  llvm::StringMap<llvm::StringSet<>> callableRuleNames;
  llvm::StringSet<> methodOwnerNames;
  llvm::StringSet<> transactionModuleNames;
  llvm::StringMap<CapturedEnumSyntax> enums;
  llvm::StringMap<ArrayAttr> structFields;
  llvm::StringMap<SmallVector<AstNode>> structDefaults;
  SmallVector<OwnerProposal> ownerProposals;
  std::unique_ptr<OwnerEnableProof> grantProof;
  TableQueryBudget queryBudget;
  // Nominal declarations are frozen before body emission. Successful
  // admissions belong to the exact source type and actual lexical Module.
  SmallVector<std::pair<std::pair<Type, Operation *>, Type>, 0>
      admittedBranchPayloads;
  bool activeValueHelper = false;
  ValueHelperDecl *activeHelperFrame = nullptr;
  FlatSymbolRefAttr activeHelperLexicalOwner;
  llvm::StringMap<std::unique_ptr<ValueHelperDecl>> valueHelpers;
  llvm::DenseMap<Value, Value> originalCaptures;
  llvm::DenseMap<Block *, llvm::DenseMap<Value, Value>> helperCaptureBindings;
  SmallVector<DictionaryAttr> activeSourceExpansion;
  SmallVector<ac::detail::AuthoredSite> authoredSites;
  LoopLoweringContext *activeLoop = nullptr;
  SmallVector<std::pair<StringRef, Value>> structuredInductions;
  SmallVector<SmallVector<StringRef>> queryArguments;
  bool queryBound(StringRef name) const {
    return llvm::any_of(queryArguments, [&](const auto &frame) {
      return llvm::is_contained(frame, name);
    });
  }
  llvm::DenseSet<size_t> dischargedPairs;
  SmallVector<MemoryCallPlan, 0> memoryPlans;
  SmallVector<ModuleDomainPlan, 0> domainPlans;
  llvm::StringSet<> memoryResultNames;
  unsigned directCallOrdinal = 0;
  llvm::DenseMap<DictionaryAttr, DirectCallSite> directCallSites;
  llvm::DenseSet<DictionaryAttr> structuralCallSites;
  llvm::StringMap<ForwardCallBinding> forwardCallBindings;
  llvm::StringSet<> queueResultNames;
  llvm::StringMap<unsigned> queueNameWrites;
  ModuleDecl *activeBehavioralDecl = nullptr;
  SmallVector<StateOwner> *activeStates = nullptr;
  RuleEvaluation *activeRule = nullptr;
  ModuleStatementContext *activeModuleStatements = nullptr;
  SourceEffectContext *activeSourceEffects = nullptr;
  llvm::StringMap<size_t> local;
  SmallVector<ModuleDecl, 0> modules;
  SmallVector<DictionaryAttr> dependencies;
  llvm::DenseMap<Value, NumericValue> numericValues;
  llvm::DenseSet<Value> arithmeticValues, fixedValues;
};

ArrayAttr portNames(OpBuilder &b, ArrayRef<Port> ports);

#include "PythonImportAggregates.inc"
#include "PythonImportAssignments.inc"
#include "PythonImportBehavior.inc"
#include "PythonImportComposition.inc"
#include "PythonImportDefaults.inc"
#include "PythonImportMemoryCalls.inc"
#include "PythonImportMemoryPreparation.inc"
#include "PythonImportQueues.inc"
#include "PythonImportRuleCall.inc"
#include "PythonImportValueHelpers.inc"
#include "PythonImportSourceCalls.inc"
#include "PythonImportTransactions.inc"
#include "StructuredSourceModule.inc"
#include "StructuredSourceStatements.inc"

std::optional<ac::detail::ValueKind>
Importer::annotationKind(const AstNode &node) {
  if (nominalAnnotation(node))
    return std::nullopt;
  if (node.kind() == "Name" && node.string("id") == "bool")
    return ac::detail::ValueKind::Boolean;
  if (node.kind() == "Subscript" && node.child("value").kind() == "Name" &&
      node.child("value").string("id") == "Annotated")
    return ac::detail::ValueKind::Integer;
  return std::nullopt;
}
NumericLoweringSite Importer::numericSite(const AstNode &node,
                                          FlatSymbolRefAttr ownerSymbol) {
  return {node.location(b.getContext(), source.path),
          sourceOccurrence(b, ownerSymbol, node),
          sourceSpan(b, source.path, node), structuredSource};
}
const NumericValue *Importer::findValueInfo(Value value) const {
  auto found = numericValues.find(value);
  return found == numericValues.end() ? nullptr : &found->second;
}
NumericValue Importer::valueInfo(Value value) const {
  auto *info = findValueInfo(value);
  return info ? *info : NumericValue{value, {}, {}};
}
void Importer::recordValueInfo(NumericValue info) {
  assert(info.value && "numeric facts require their SSA identity");
  if (isa<ac::EnumType>(info.value.getType())) {
    forgetValueInfo(info.value);
    return;
  }
  numericValues[info.value] = std::move(info);
}
void Importer::forgetValueInfo(Value value) { numericValues.erase(value); }
void Importer::mapValueFacts(Value original, Value mapped, bool sparse) {
  // Equivalent SSA identities inherit facts exactly. In particular, a missing
  // interval is not reconstructed from the mapped value's physical width.
  auto info = valueInfo(original);
  bool meaningful = info.sourceKind || info.interval || info.closedSourceConstant;
  if (!sparse || meaningful) {
    info.value = mapped;
    recordValueInfo(std::move(info));
  }
  if (fixedValues.contains(original))
    fixedValues.insert(mapped);
  if (arithmeticValues.contains(original))
    arithmeticValues.insert(mapped);
}
void Importer::forgetValueFacts(Value value) {
  forgetValueInfo(value);
  fixedValues.erase(value);
  arithmeticValues.erase(value);
}
void Importer::remember(Value value, std::optional<ac::detail::ValueKind> kind,
                        std::optional<IntegerInterval> interval,
                        Attribute closed) {
  if (isa<ac::EnumType>(value.getType())) {
    forgetValueInfo(value);
    return;
  }
  if (!interval && kind == ac::detail::ValueKind::Integer) {
    auto bits = dyn_cast<ac::BitsType>(value.getType());
    Operation *site = value.getDefiningOp();
    if (auto argument = dyn_cast<BlockArgument>(value))
      site = argument.getOwner()->getParentOp();
    ac::HardwareAnalysis analysis(*body);
    auto integer = bits ? bits.getLiteralWidth() : ac::MathIntAttr();
    if (bits && !integer && analysis.isStaticEvaluable(bits.getWidth(), {})) {
      auto width = analysis.evaluateStatic(bits.getWidth(), {}, site);
      if (succeeded(width))
        integer = dyn_cast<ac::MathIntAttr>(*width);
    }
    if (integer) {
      llvm::APSInt amount(integer.getCanonicalValue());
      if (!amount.isNegative() && !amount.isZero() &&
          amount.getActiveBits() <= std::numeric_limits<unsigned>::digits &&
          amount.getZExtValue() < std::numeric_limits<unsigned>::max()) {
        unsigned count = static_cast<unsigned>(amount.getZExtValue());
        llvm::APInt upper(count + 1, 0);
        upper.setBit(count);
        interval = IntegerInterval{llvm::APSInt::getUnsigned(0),
                                   llvm::APSInt(std::move(upper), true)};
      }
    }
  }
  recordValueInfo({value, kind, std::move(interval), closed});
}
Value Importer::captureValue(Block *block, Value original, Location location) {
  Value argument = block->addArgument(original.getType(), location);
  Value root = originalCaptures.lookup(original);
  if (!root) root = original;
  originalCaptures[argument] = root;
  helperCaptureBindings[block][root] = argument;
  mapValueFacts(original, argument);
  return argument;
}
FailureOr<bool> Importer::equivalentBoundaryTypes(Type actual, Type declared,
                                                  Operation *site) {
  if (ac::areEquivalentHardwareTypes(actual, declared))
    return true;
  ac::HardwareAnalysis analysis(*body);
  auto resolvedActual = analysis.resolveType(actual, {}, site);
  if (failed(resolvedActual))
    return failure();
  auto resolvedDeclared = analysis.resolveType(declared, {}, site);
  if (failed(resolvedDeclared))
    return failure();
  return ac::areEquivalentHardwareTypes(*resolvedActual, *resolvedDeclared);
}
Value Importer::boundaryBitsIdentity(Value value, Type target,
                                     const AstNode &node, OpBuilder &at,
                                     FlatSymbolRefAttr ownerSymbol) {
  auto result =
      createOp(at, node.location(b.getContext(), source.path),
               ac::BitsExtractOp::getOperationName(), {value},
               TypeRange{target},
               {at.getNamedAttr("low", literal(0, node, ownerSymbol))})
          ->getResult(0);
  mapValueFacts(value, result);
  return result;
}
FailureOr<Value> Importer::boundary(Value value, const Port &destination,
                                    const AstNode &node, OpBuilder &at,
                                    FlatSymbolRefAttr ownerSymbol) {
  auto info = valueInfo(value);
  if (destination.sourceKind && info.sourceKind &&
      destination.sourceKind != info.sourceKind)
    return error()
           << "source Boolean and Integer kinds cannot be implicitly converted";
  auto equivalent = equivalentBoundaryTypes(value.getType(), destination.type,
                                            at.getBlock()->getParentOp());
  if (failed(equivalent))
    return failure();
  if (isa<ac::EnumType>(value.getType()) ||
      isa<ac::EnumType>(destination.type)) {
    if (!*equivalent)
      return error() << "nominal enum boundary hardware type mismatch";
    return value;
  }
  bool negative = info.interval && info.interval->lower.isNegative();
  if (arithmeticValues.contains(value) || negative || !*equivalent) {
    if (destination.sourceKind != ac::detail::ValueKind::Integer ||
        info.sourceKind != ac::detail::ValueKind::Integer)
      return error() << "mathematical boundary requires known Integer source "
                        "and destination kinds";
    if (*equivalent && isa<ac::BitsType>(destination.type) &&
        !ac::areEquivalentHardwareTypes(value.getType(), destination.type)) {
      value =
          boundaryBitsIdentity(value, destination.type, node, at, ownerSymbol);
      info = valueInfo(value);
    }
    auto converted =
        lowerExactIntegerBoundary(at, numericSite(node, ownerSymbol), info,
                                  dyn_cast<ac::BitsType>(destination.type));
    if (failed(converted))
      return failure();
    remember(*converted, info.sourceKind, info.interval,
             info.closedSourceConstant);
    if (arithmeticValues.contains(value))
      arithmeticValues.insert(*converted);
    return *converted;
  }
  if (isa<ac::BitsType>(value.getType()) &&
      isa<ac::BitsType>(destination.type) &&
      !ac::areEquivalentHardwareTypes(value.getType(), destination.type))
    return boundaryBitsIdentity(value, destination.type, node, at, ownerSymbol);
  return value;
}

FailureOr<NumericValue> Importer::predicateView(Value value,
                                                const AstNode &node,
                                                FlatSymbolRefAttr ownerSymbol) {
  using ac::detail::ValueKind;
  auto diagnostic = [&] {
    return mlir::emitError(node.location(b.getContext(), source.path));
  };
  auto info = valueInfo(value);
  if (info.sourceKind == ValueKind::Integer)
    return diagnostic()
           << "conditional requires a Boolean source condition, not Integer";
  if (!ac::areEquivalentHardwareTypes(value.getType(),
                                      bits(1, node, ownerSymbol)) ||
      (info.sourceKind != ValueKind::Boolean && !fixedValues.contains(value)))
    return diagnostic()
           << "conditional requires authoritative Boolean or bits[1]";
  // Authority is local to this predicate use, never assigned to its producer.
  info.sourceKind = ValueKind::Boolean;
  return info;
}

FailureOr<SourceChoice> Importer::sourceChoice(Value value,
                                               const AstNode &node) {
  SourceChoice choice{value, std::nullopt};
  // Private facts on a fixed wire do not grant logical source-constant
  // authority.
  if (fixedValues.contains(value))
    return choice;
  auto info = valueInfo(value);
  if (!info.closedSourceConstant)
    return choice;
  using ac::detail::ValueKind;
  if ((info.sourceKind == ValueKind::Integer &&
       isa<ac::MathIntAttr>(info.closedSourceConstant)) ||
      (info.sourceKind == ValueKind::Boolean &&
       isa<BoolAttr>(info.closedSourceConstant))) {
    choice.constant = ClosedSourceConstant{info.closedSourceConstant};
    return choice;
  }
  return mlir::emitError(node.location(b.getContext(), source.path))
         << "closed source constant disagrees with source kind";
}

LogicalResult Importer::propagateClosed(Value result,
                                        ac::detail::ValueOpcode opcode,
                                        ArrayRef<Value> operands,
                                        const AstNode &node) {
  if (fixedValues.contains(result) || !valueInfo(result).sourceKind)
    return success();
  auto contract = ac::detail::getValueOpcodeInfo(opcode);
  if (valueInfo(result).sourceKind != contract.result)
    return success();
  SmallVector<Attribute> constants;
  for (auto [index, operand] : llvm::enumerate(operands)) {
    auto choice = sourceChoice(operand, node);
    if (failed(choice))
      return failure();
    if (!choice->constant)
      return success();
    auto constraint = contract.operands[index];
    Attribute constant = choice->constant->value;
    // The admitted one-bit Boolean XOR/comparisons use the existing exact
    // comparison evaluator on Boolean-to-Integer constants only. Producer
    // source facts remain Boolean.
    if (constraint == ac::detail::ValueKindConstraint::Integer &&
        contract.result == ac::detail::ValueKind::Boolean &&
        isa<BoolAttr>(constant)) {
      auto converted = ac::detail::evaluateValue(
          ac::detail::ValueOpcode::ToInt, {constant}, [&] {
            return mlir::emitError(node.location(b.getContext(), source.path));
          });
      if (failed(converted))
        return failure();
      constant = *converted;
    }
    if ((constraint == ac::detail::ValueKindConstraint::Integer &&
         !isa<ac::MathIntAttr>(constant)) ||
        (constraint == ac::detail::ValueKindConstraint::Boolean &&
         !isa<BoolAttr>(constant)))
      return success();
    constants.push_back(constant);
  }
  auto evaluated = ac::detail::evaluateValue(opcode, constants, [&] {
    return mlir::emitError(node.location(b.getContext(), source.path));
  });
  if (failed(evaluated))
    return failure();
  return recordClosed(result, *evaluated, node);
}

LogicalResult Importer::recordClosed(Value result, Attribute constant,
                                     const AstNode &node) {
  auto info = valueInfo(result);
  info.closedSourceConstant = constant;
  if (auto integer = dyn_cast<ac::MathIntAttr>(constant)) {
    auto upper = ac::detail::evaluateValue(
        ac::detail::ValueOpcode::Add,
        {constant,
         ac::MathIntAttr::get(b.getContext(), llvm::APSInt::getUnsigned(1))},
        [&] {
          return mlir::emitError(node.location(b.getContext(), source.path));
        });
    if (failed(upper))
      return failure();
    info.interval = IntegerInterval{
        llvm::APSInt(integer.getCanonicalValue()),
        llvm::APSInt(cast<ac::MathIntAttr>(*upper).getCanonicalValue())};
  }
  recordValueInfo(std::move(info));
  return success();
}

void Importer::refineSelectFacts(Value result, Value condition, Value yes,
                                 Value no, const AstNode &node,
                                 FlatSymbolRefAttr owner) {
  auto compare = condition.getDefiningOp<ac::BitsCompareOp>();
  if (!compare || result == yes || result == no)
    return;
  auto unsignedValue = [&](Value value, const NumericValue &info) {
    return isa<ac::BitsType>(value.getType()) &&
           info.sourceKind != ac::detail::ValueKind::Boolean &&
           (!info.interval || !info.interval->lower.isNegative()) &&
           (fixedValues.contains(value) ||
            (info.sourceKind == ac::detail::ValueKind::Integer &&
             info.interval));
  };
  auto literalWidth = [](Value value) -> std::optional<uint64_t> {
    auto type = dyn_cast<ac::BitsType>(value.getType());
    auto integer = type ? type.getLiteralWidth() : ac::MathIntAttr();
    if (!integer)
      return std::nullopt;
    llvm::APSInt width(integer.getCanonicalValue());
    if (width.isNegative() || width.isZero() || width.getActiveBits() > 64)
      return std::nullopt;
    return width.getZExtValue();
  };
  auto refine = [&](Value selected, Value fallback,
                    bool whenTrue) -> std::optional<IntegerInterval> {
    Value constant;
    StringRef predicate = compare.getPredicate();
    if (selected == compare.getLhs())
      constant = compare.getRhs();
    else if (selected == compare.getRhs()) {
      constant = compare.getLhs();
      predicate = predicate == "ult"   ? "ugt"
                  : predicate == "ule" ? "uge"
                  : predicate == "ugt" ? "ult"
                  : predicate == "uge" ? "ule"
                                       : predicate;
    } else
      return std::nullopt;
    const NumericValue empty{};
    auto facts = [&](Value value) -> const NumericValue & {
      auto *found = findValueInfo(value);
      return found ? *found : empty;
    };
    const auto &selectedInfo = facts(selected), &constantInfo = facts(constant),
               &fallbackInfo = facts(fallback);
    if (!unsignedValue(selected, selectedInfo) ||
        !unsignedValue(constant, constantInfo) ||
        !unsignedValue(fallback, fallbackInfo))
      return std::nullopt;
    auto c =
        dyn_cast_or_null<ac::MathIntAttr>(constantInfo.closedSourceConstant);
    auto k =
        dyn_cast_or_null<ac::MathIntAttr>(fallbackInfo.closedSourceConstant);
    auto width = literalWidth(selected);
    if (!c || !k || !width)
      return std::nullopt;
    return refineUnsignedSelectInterval(numericSite(node, owner), predicate,
                                        whenTrue, selectedInfo.interval, *width,
                                        llvm::APSInt(c.getCanonicalValue()),
                                        llvm::APSInt(k.getCanonicalValue()));
  };
  auto interval = refine(yes, no, true);
  if (!interval)
    interval = refine(no, yes, false);
  if (!interval)
    return;
  // The original graph and authority are already established. Only the fresh
  // result interval changes; singleton facts do not establish a constant/known
  // bit.
  auto info = valueInfo(result);
  info.interval = std::move(interval);
  recordValueInfo(std::move(info));
}

FailureOr<PreparedScalarJoin> Importer::prepareScalarJoin(
    const NumericValue &condition, SourceChoice yes, SourceChoice no,
    std::optional<BindingBoundary> binding, const AstNode &node,
    OpBuilder &thenAt, OpBuilder &elseAt, FlatSymbolRefAttr ownerSymbol) {
  using ac::detail::ValueKind;
  if (binding) {
    auto a = applyBindingBoundary(yes.value, *binding, node, thenAt, ownerSymbol);
    auto c = applyBindingBoundary(no.value, *binding, node, elseAt, ownerSymbol);
    if (failed(a) || failed(c))
      return failure();
    auto trueChoice = sourceChoice(*a, node);
    auto falseChoice = sourceChoice(*c, node);
    if (failed(trueChoice) || failed(falseChoice))
      return failure();
    yes = *trueChoice;
    no = *falseChoice;
  }
  if (!isa<ac::BitsType>(yes.value.getType()) ||
      !isa<ac::BitsType>(no.value.getType()))
    return mlir::emitError(node.location(b.getContext(), source.path))
           << "changed branch local requires a scalar Bits representation";
  bool yesFixed = fixedValues.contains(yes.value);
  bool noFixed = fixedValues.contains(no.value);
  if (yesFixed != noFixed) {
    auto &constant = yesFixed ? no : yes;
    Type target = (yesFixed ? yes : no).value.getType();
    if (!constant.constant)
      return mlir::emitError(node.location(b.getContext(), source.path))
             << "fixed branch peer requires a closed source Integer or Boolean "
                "constant";
    if (isa<BoolAttr>(constant.constant->value) &&
        !ac::areEquivalentHardwareTypes(target, bits(1, node, ownerSymbol)))
      return mlir::emitError(node.location(b.getContext(), source.path))
             << "closed Boolean branch requires a bits[1] peer";
    auto converted = unsignedBoundary(constant.value, target, node,
                                      yesFixed ? elseAt : thenAt, ownerSymbol);
    if (failed(converted))
      return failure();
    constant.value = *converted;
    yesFixed = noFixed = true;
  }
  PreparedScalarJoin prepared;
  prepared.whenTrue = prepared.refinementTrue = yes.value;
  prepared.whenFalse = prepared.refinementFalse = no.value;
  prepared.resultBoundary = std::move(binding);
  prepared.fixedBits = yesFixed && noFixed;
  if (prepared.fixedBits) {
    if (!ac::areEquivalentHardwareTypes(yes.value.getType(), no.value.getType()))
      return error() << "branch values require equal hardware types";
    prepared.resultType = cast<ac::BitsType>(yes.value.getType());
    return prepared;
  }
  auto a = valueInfo(yes.value), c = valueInfo(no.value);
  if (a.sourceKind && c.sourceKind && a.sourceKind != c.sourceKind)
    return mlir::emitError(node.location(b.getContext(), source.path))
           << "conditional branches have different known Boolean and Integer "
              "kinds";
  prepared.mathematical = arithmeticValues.contains(yes.value) ||
                          arithmeticValues.contains(no.value) ||
                          (a.interval && a.interval->lower.isNegative()) ||
                          (c.interval && c.interval->lower.isNegative()) ||
                          !ac::areEquivalentHardwareTypes(yes.value.getType(),
                                                         no.value.getType());
  if (prepared.mathematical) {
    auto numeric = prepareExactIntegerSelect(thenAt, numericSite(node, ownerSymbol),
                                            condition, a, c);
    if (failed(numeric))
      return failure();
    auto yesArm = materializeExactIntegerSelectArm(
        thenAt, numericSite(node, ownerSymbol), *numeric, SelectArm::Then);
    auto noArm = materializeExactIntegerSelectArm(
        elseAt, numericSite(node, ownerSymbol), *numeric, SelectArm::Else);
    if (failed(yesArm) || failed(noArm))
      return failure();
    prepared.whenTrue = *yesArm;
    prepared.whenFalse = *noArm;
    prepared.resultType = numeric->resultType;
    prepared.sourceKind = ValueKind::Integer;
    prepared.interval = std::move(numeric->resultInterval);
  } else {
    prepared.resultType = cast<ac::BitsType>(yes.value.getType());
    prepared.sourceKind = a.sourceKind == c.sourceKind ? a.sourceKind : std::nullopt;
    if (a.interval && c.interval)
      prepared.interval = IntegerInterval{
          llvm::APSInt::compareValues(a.interval->lower, c.interval->lower) < 0
              ? a.interval->lower : c.interval->lower,
          llvm::APSInt::compareValues(a.interval->upper, c.interval->upper) > 0
              ? a.interval->upper : c.interval->upper};
  }
  auto guard = dyn_cast_or_null<BoolAttr>(condition.closedSourceConstant);
  if (guard && yes.constant && no.constant)
    prepared.closedSourceConstant = guard.getValue() ? yes.constant->value
                                                   : no.constant->value;
  return prepared;
}

FailureOr<Value> Importer::finishScalarJoin(
    Value selected, const PreparedScalarJoin &prepared,
    const NumericValue &condition, const AstNode &node, OpBuilder &after,
    FlatSymbolRefAttr ownerSymbol) {
  if (!selected || !ac::areEquivalentHardwareTypes(selected.getType(),
                                                  prepared.resultType))
    return error() << "scalar join result type disagrees with prepared arms";
  // A join records the facts proved across its arms. It is not an exact SSA
  // mapping and must never inherit one arm's constant or interval wholesale.
  if (prepared.fixedBits)
    fixedValues.insert(selected);
  else {
    remember(selected, prepared.sourceKind, prepared.interval);
    if (prepared.mathematical)
      arithmeticValues.insert(selected);
  }
  refineSelectFacts(selected, condition.value, prepared.refinementTrue,
                    prepared.refinementFalse, node, ownerSymbol);
  if (prepared.closedSourceConstant &&
      failed(recordClosed(selected, prepared.closedSourceConstant, node)))
    return failure();
  if (prepared.resultBoundary)
    return applyBindingBoundary(selected, *prepared.resultBoundary, node, after,
                                ownerSymbol);
  return selected;
}

FailureOr<Type> Importer::resolveBranchPayloadType(
    Type type, OpBuilder &at, const AstNode &node) {
  Operation *parent = at.getInsertionBlock()->getParentOp();
  ac::HardwareBindings bindings;
  bindings.owner = sourceHardwareOwner(parent);
  auto chargeAdmission = [&](uint64_t work, uint64_t bytes) -> LogicalResult {
    TableQueryCharge charge;
    std::string reason;
    bool fits = TableQueryBudget::add(charge, TableQueryResource::Work, work) &&
                TableQueryBudget::add(charge, TableQueryResource::Slots,
                                      bytes / 8 + (bytes % 8 != 0));
    if (!fits || !queryBudget.reserve(charge, reason))
      return mlir::emitError(node.location(b.getContext(), source.path))
             << "source nominal payload: "
             << (fits ? reason : "closure cost counter exhausted");
    return success();
  };
  if (failed(chargeAdmission(admittedBranchPayloads.size() + 1, 0)))
    return failure();
  auto key = std::make_pair(type, bindings.owner);
  for (const auto &entry : admittedBranchPayloads)
    if (entry.first == key) return entry.second;
  ac::HardwareAnalysis analysis(*body);
  auto result = ac::detail::resolveSourceBranchResultType(
      type, analysis, bindings, bindings.owner, chargeAdmission);
  if (failed(result)) return failure();
  if (admittedBranchPayloads.size() == admittedBranchPayloads.capacity()) {
    uint64_t old = admittedBranchPayloads.capacity();
    if (old > (admittedBranchPayloads.max_size() - 1) / 2)
      return error() << "source nominal admission cache storage overflow";
    uint64_t capacity = old * 2 + 1;
    using Entry = typename decltype(admittedBranchPayloads)::value_type;
    if (capacity > std::numeric_limits<uint64_t>::max() / sizeof(Entry))
      return error() << "source nominal admission cache storage overflow";
    if (failed(chargeAdmission(admittedBranchPayloads.size(), capacity * sizeof(Entry))))
      return failure();
    admittedBranchPayloads.reserve(capacity);
  }
  admittedBranchPayloads.push_back({key, *result});
  return *result;
}

FailureOr<PreparedNominalJoin> Importer::prepareNominalJoin(
    Value yes, Value no, std::optional<BindingBoundary> binding,
    const AstNode &node, OpBuilder &thenAt, OpBuilder &elseAt,
    FlatSymbolRefAttr ownerSymbol) {
  if (!isa<ac::EnumType, ac::StructType>(yes.getType()) ||
      !isa<ac::EnumType, ac::StructType>(no.getType()))
    return error() << "changed branch local requires matching Bits or nominal payloads";
  if (yes.getType() != no.getType())
    return error() << "branch values require identical nominal types";
  if (sourceHardwareOwner(thenAt.getInsertionBlock()->getParentOp()) !=
      sourceHardwareOwner(elseAt.getInsertionBlock()->getParentOp()))
    return error() << "nominal branch arms require the same lexical module";
  auto trueType = resolveBranchPayloadType(yes.getType(), thenAt, node);
  if (failed(trueType)) return failure();
  if (binding) {
    auto a = applyBindingBoundary(yes, *binding, node, thenAt, ownerSymbol);
    auto c = applyBindingBoundary(no, *binding, node, elseAt, ownerSymbol);
    if (failed(a) || failed(c)) return failure();
    yes = *a;
    no = *c;
  }
  if (yes.getType() != *trueType || no.getType() != *trueType)
    return error() << "nominal branch binding changed payload identity";
  return PreparedNominalJoin{yes, no, *trueType, std::move(binding)};
}

FailureOr<Value> Importer::finishNominalJoin(
    Value selected, const PreparedNominalJoin &prepared, const AstNode &node,
    OpBuilder &at, FlatSymbolRefAttr ownerSymbol) {
  if (!selected || selected.getType() != prepared.resultType)
    return error() << "nominal join result disagrees with prepared arms";
  if (prepared.resultBoundary)
    return applyBindingBoundary(selected, *prepared.resultBoundary, node, at,
                                ownerSymbol);
  return selected;
}

FailureOr<Value> Importer::joinSourceValues(const NumericValue &condition,
                                            SourceChoice yes, SourceChoice no,
                                            const AstNode &node, OpBuilder &at,
                                            FlatSymbolRefAttr ownerSymbol) {
  if (yes.value == no.value)
    return yes.value;
  if (!isa<ac::BitsType>(yes.value.getType()) ||
      !isa<ac::BitsType>(no.value.getType()))
    return select(condition.value, yes.value, no.value, node, at, ownerSymbol);
  auto prepared = prepareScalarJoin(condition, yes, no, std::nullopt, node, at,
                                    at, ownerSymbol);
  if (failed(prepared))
    return failure();
  auto result = select(condition.value, prepared->whenTrue, prepared->whenFalse,
                       node, at, ownerSymbol);
  if (failed(result))
    return failure();
  return finishScalarJoin(*result, *prepared, condition, node, at, ownerSymbol);
}

BindingBoundary Importer::inferredBoundary(StringRef name, Value value,
                                           const AstNode &node, bool declared) {
  auto info = valueInfo(value);
  Type type = !declared && info.sourceKind == ac::detail::ValueKind::Integer
                  ? Type()
                  : value.getType();
  return {
      {name.str(), type, node, info.sourceKind, fixedValues.contains(value)},
      declared,
      declared ? IntegerBoundaryMode::Representation
               : IntegerBoundaryMode::Inferred};
}

BindingBoundary Importer::ownerBoundary(const StateOwner &state) {
  auto annotation = state.node.kind() == "AnnAssign"
                        ? state.node.child("annotation")
                        : state.node.child("value").child("func");
  return {{state.name, state.type, annotation, annotationKind(annotation),
           fixedAnnotation(annotation)},
          true};
}

void Importer::rememberState(Value value, const StateOwner &state) {
  auto contract = ownerBoundary(state).contract();
  remember(value, contract.sourceKind);
  if (contract.fixedBits) fixedValues.insert(value);
  else fixedValues.erase(value);
}

bool Importer::sameBindingBoundary(const BindingBoundary &a,
                                   const BindingBoundary &c) {
  return sameBindingContract(a, c) &&
         (a.contract().sourceKind != ac::detail::ValueKind::Integer ||
          a.integerMode == c.integerMode);
}

bool Importer::sameBindingContract(const BindingBoundary &a,
                                   const BindingBoundary &c) {
  return a.contract().sourceKind == c.contract().sourceKind &&
         a.contract().fixedBits == c.contract().fixedBits &&
         ((!a.contract().type && !c.contract().type) ||
          (a.contract().type && c.contract().type &&
           ac::areEquivalentHardwareTypes(a.contract().type, c.contract().type)));
}

FailureOr<Value> Importer::applyBindingBoundary(Value value,
                                                const BindingBoundary &binding,
                                                const AstNode &node,
                                                OpBuilder &at,
                                                FlatSymbolRefAttr ownerSymbol) {
  using ac::detail::ValueKind;
  const Port &contract = binding.contract();
  auto info = valueInfo(value);
  if (contract.sourceKind &&
      (info.sourceKind != contract.sourceKind || fixedValues.contains(value)))
    return mlir::emitError(node.location(b.getContext(), source.path))
           << "binding boundary requires declared "
           << (contract.sourceKind == ValueKind::Boolean ? "Boolean"
                                                         : "Integer")
           << " source kind";
  if (contract.fixedBits)
    return unsignedBoundary(value, contract.type, node, at, ownerSymbol);
  if (!contract.type)
    return value;
  if (contract.sourceKind == ValueKind::Integer) {
    if (binding.integerMode == IntegerBoundaryMode::Inferred)
      return value;
    if (binding.integerMode == IntegerBoundaryMode::Representation) {
      if (!ac::areEquivalentHardwareTypes(value.getType(), contract.type))
        return mlir::emitError(node.location(b.getContext(), source.path))
               << "Integer representation binding requires original hardware "
                  "type";
      return value;
    }
    // An unsigned Integer carried by the same symbolic Bits width already
    // satisfies this range boundary. Specialization evaluates the shared width.
    auto sourceBits = dyn_cast<ac::BitsType>(value.getType());
    if (!info.interval && sourceBits && !sourceBits.getLiteralWidth() &&
        !arithmeticValues.contains(value) &&
        ac::areEquivalentHardwareTypes(sourceBits, contract.type))
      return value;
    auto converted =
        lowerExactIntegerBoundary(at, numericSite(node, ownerSymbol), info,
                                  dyn_cast<ac::BitsType>(contract.type));
    if (failed(converted))
      return failure();
    if (*converted != value) {
      remember(*converted, info.sourceKind, info.interval,
               info.closedSourceConstant);
      if (arithmeticValues.contains(value))
        arithmeticValues.insert(*converted);
    }
    return *converted;
  }
  if (!ac::areEquivalentHardwareTypes(value.getType(), contract.type)) {
    auto equivalent = equivalentBoundaryTypes(value.getType(), contract.type,
                                             at.getBlock()->getParentOp());
    if (failed(equivalent))
      return failure();
    if (!*equivalent)
      return mlir::emitError(node.location(b.getContext(), source.path))
             << "binding boundary hardware type mismatch";
    if (isa<ac::TableType>(contract.type))
      return exactHelperValue(value, contract.type, node, at, ownerSymbol);
  }
  if (isa<ac::BitsType>(contract.type) && !contract.sourceKind)
    return mlir::emitError(node.location(b.getContext(), source.path))
           << "binding boundary requires authoritative source kind";
  return value;
}

bool Importer::hasUnchangedIncomingBinding(StringRef name,
                                           const BranchEnvironment &incoming,
                                           const BranchEnvironment &yes,
                                           const BranchEnvironment &no) {
  auto original = incoming.values.find(name);
  auto a = yes.values.find(name), c = no.values.find(name);
  if (original == incoming.values.end() || a == yes.values.end() ||
      c == no.values.end() || a->second != original->second ||
      c->second != original->second)
    return false;
  auto originalBoundary = incoming.boundaries.find(name);
  auto aBoundary = yes.boundaries.find(name),
       cBoundary = no.boundaries.find(name);
  return originalBoundary != incoming.boundaries.end() &&
         aBoundary != yes.boundaries.end() &&
         cBoundary != no.boundaries.end() &&
         aBoundary->second.declared == originalBoundary->second.declared &&
         cBoundary->second.declared == originalBoundary->second.declared &&
         sameBindingBoundary(aBoundary->second, originalBoundary->second) &&
         sameBindingBoundary(cBoundary->second, originalBoundary->second);
}

FailureOr<BranchEnvironment> Importer::joinBranches(
    const NumericValue &condition, const BranchEnvironment &incoming,
    const BranchEnvironment &yes, const BranchEnvironment &no,
    const AstNode &node, OpBuilder &at, FlatSymbolRefAttr ownerSymbol,
    ac::SourceBranchOp sourceBranch) {
  BranchEnvironment joined;
  joined.boundaries = incoming.boundaries;
  joined.ambient = incoming.ambient;
  if (incoming.continuation) {
    auto selected = select(condition.value, yes.continuation, no.continuation,
                           node, at, ownerSymbol);
    if (failed(selected))
      return failure();
    auto continued =
        checkAnd(incoming.continuation, *selected, node, at, ownerSymbol);
    if (failed(continued))
      return failure();
    joined.continuation = *continued;
  }
  // Declarations constrain every retained path, including a path without a
  // value. Inferred partial bindings do not survive the join.
  for (const auto *branch : {&yes, &no})
    for (const auto &item : branch->boundaries) {
      if (!item.second.declared)
        continue;
      auto existing = joined.boundaries.find(item.first());
      if (existing != joined.boundaries.end() && existing->second.declared) {
        if (!sameBindingBoundary(existing->second, item.second))
          return mlir::emitError(node.location(b.getContext(), source.path))
                 << "branch declarations have incompatible binding boundaries";
        // Both arms usually inherit this exact declaration. Keep the existing
        // binding instead of copying its name and source path again per arm.
        continue;
      }
      joined.boundaries[item.first()] = item.second;
    }
  // The rich join variant needs an explicit inline capacity with LLVM 22.
  // Keep upstream's zero-inline-storage policy; larger joins grow dynamically.
  SmallVector<PreparedBranchJoin, 0> prepared;
  SmallVector<StringRef> resultNames;
  std::optional<OpBuilder> thenAt, elseAt;
  if (sourceBranch) {
    thenAt.emplace(OpBuilder::atBlockEnd(&sourceBranch.getThenRegion().front()));
    elseAt.emplace(OpBuilder::atBlockEnd(&sourceBranch.getElseRegion().front()));
  }
  auto joinBinding = [&](StringRef name, Value yesValue) -> LogicalResult {
    auto opposite = no.values.find(name);
    if (opposite == no.values.end())
      return success();
    if (hasUnchangedIncomingBinding(name, incoming, yes, no)) {
      joined.values[name] = incoming.values.lookup(name);
      return success();
    }
    Value noValue = opposite->second;
    auto binding = joined.boundaries.find(name);
    if (sourceBranch && (!isa<ac::BitsType>(yesValue.getType()) ||
                         !isa<ac::BitsType>(noValue.getType()))) {
      auto nominal = prepareNominalJoin(
          yesValue, noValue,
          binding == joined.boundaries.end()
              ? std::nullopt : std::optional<BindingBoundary>(binding->second),
          node, *thenAt, *elseAt, ownerSymbol);
      if (failed(nominal)) return failure();
      prepared.emplace_back(std::move(*nominal));
      resultNames.push_back(name);
      return success();
    }
    if (sourceBranch || (isa<ac::BitsType>(yesValue.getType()) &&
                         isa<ac::BitsType>(noValue.getType()))) {
      auto a = sourceChoice(yesValue, node);
      auto c = sourceChoice(noValue, node);
      if (failed(a) || failed(c))
        return failure();
      auto scalar = prepareScalarJoin(
          condition, *a, *c,
          binding == joined.boundaries.end()
              ? std::nullopt : std::optional<BindingBoundary>(binding->second),
          node, sourceBranch ? *thenAt : at, sourceBranch ? *elseAt : at,
          ownerSymbol);
      if (failed(scalar))
        return failure();
      if (sourceBranch) {
        prepared.push_back(std::move(*scalar));
        resultNames.push_back(name);
      } else {
        auto selected = select(condition.value, scalar->whenTrue,
                               scalar->whenFalse, node, at, ownerSymbol);
        if (failed(selected))
          return failure();
        auto value = finishScalarJoin(*selected, *scalar, condition, node, at,
                                      ownerSymbol);
        if (failed(value))
          return failure();
        joined.values[name] = *value;
        if (binding == joined.boundaries.end())
          joined.boundaries[name] = inferredBoundary(name, *value, node);
      }
      return success();
    }
    if (binding != joined.boundaries.end()) {
      auto a = applyBindingBoundary(yesValue, binding->second, node, at,
                                    ownerSymbol);
      auto c = applyBindingBoundary(noValue, binding->second, node, at,
                                    ownerSymbol);
      if (failed(a) || failed(c))
        return failure();
      yesValue = *a;
      noValue = *c;
    }
    auto a = sourceChoice(yesValue, node);
    auto c = sourceChoice(noValue, node);
    if (failed(a) || failed(c))
      return failure();
    auto value = joinSourceValues(condition, *a, *c, node, at, ownerSymbol);
    if (failed(value))
      return failure();
    if (binding != joined.boundaries.end()) {
      auto converted = applyBindingBoundary(*value, binding->second, node, at,
                                             ownerSymbol);
      if (failed(converted))
        return failure();
      value = *converted;
    } else {
      joined.boundaries[name] = inferredBoundary(name, *value, node);
    }
    joined.values[name] = *value;
    return success();
  };
  if (sourceBranch) {
    // The two arm environments have separate existing copy fees. Reserve the
    // temporary join facts and arm/yield/result handles before allocation.
    TableQueryCharge charge;
    std::string reason;
    uint64_t resultCount = 0;
    for (const auto &item : yes.values) {
      if (failed(chargeLoopDescriptorWork(node, "source join binding measurement")))
        return failure();
      if (no.values.contains(item.first()) &&
          !hasUnchangedIncomingBinding(item.first(), incoming, yes, no))
        ++resultCount;
    }
    constexpr uint64_t resultSlots = (sizeof(PreparedBranchJoin) + 7) / 8 + 5;
    bool fits = TableQueryBudget::addProduct(charge, TableQueryResource::Slots,
                                             resultCount, resultSlots) &&
                TableQueryBudget::addProduct(charge, TableQueryResource::Work,
                                             resultCount, 4);
    if (!fits || !queryBudget.reserve(charge, reason))
      return mlir::emitError(node.location(b.getContext(), source.path))
             << "source branch result preparation: "
             << (fits ? reason : "result storage counter exhausted");
    SmallVector<StringRef> names;
    names.reserve(resultCount);
    prepared.reserve(resultCount);
    resultNames.reserve(resultCount);
    for (const auto &item : yes.values) {
      if (!no.values.contains(item.first()))
        continue;
      if (hasUnchangedIncomingBinding(item.first(), incoming, yes, no)) {
        if (failed(joinBinding(item.first(), item.second)))
          return failure();
      } else {
        names.push_back(item.first());
      }
    }
    llvm::sort(names);
    for (StringRef name : names)
      if (failed(joinBinding(name, yes.values.lookup(name))))
        return failure();
    SmallVector<Value> trueValues, falseValues;
    SmallVector<Type> resultTypes;
    for (const PreparedBranchJoin &join : prepared)
      std::visit([&](const auto &payload) {
        trueValues.push_back(payload.whenTrue);
        falseValues.push_back(payload.whenFalse);
        resultTypes.push_back(payload.resultType);
      }, join);
    auto loc = node.location(b.getContext(), source.path);
    createOp(*thenAt, loc, ac::YieldOp::getOperationName(), trueValues, {}, {});
    createOp(*elseAt, loc, ac::YieldOp::getOperationName(), falseValues, {}, {});
    OperationState state(loc, ac::SourceBranchOp::getOperationName());
    state.addOperands(sourceBranch.getCondition());
    state.addTypes(resultTypes);
    state.addAttributes(sourceBranch->getAttrs());
    state.addRegion()->takeBody(sourceBranch.getThenRegion());
    state.addRegion()->takeBody(sourceBranch.getElseRegion());
    Operation *complete = at.create(state);
    sourceBranch.erase();
    for (auto [index, name] : llvm::enumerate(resultNames)) {
      auto value = std::visit([&](const auto &payload) -> FailureOr<Value> {
        using Join = std::decay_t<decltype(payload)>;
        if constexpr (std::is_same_v<Join, PreparedScalarJoin>)
          return finishScalarJoin(complete->getResult(index), payload, condition,
                                  node, at, ownerSymbol);
        else
          return finishNominalJoin(complete->getResult(index), payload, node,
                                   at, ownerSymbol);
      }, prepared[index]);
      if (failed(value))
        return failure();
      joined.values[name] = *value;
      if (!joined.boundaries.contains(name))
        joined.boundaries[name] = inferredBoundary(name, *value, node);
    }
  } else {
    for (const auto &item : yes.values)
      if (failed(joinBinding(item.first(), item.second)))
        return failure();
  }
  for (const auto &item : incoming.writes) {
    auto value = select(condition.value, yes.writes.lookup(item.first()),
                        no.writes.lookup(item.first()), node, at, ownerSymbol);
    if (failed(value))
      return failure();
    joined.writes[item.first()] = *value;
  }
  return joined;
}

DictionaryAttr Importer::namespaceSite(const AstNode &node) {
  SmallVector<Attribute> path;
  for (const AstStep &step : node.path) {
    if (step.index)
      path.push_back(b.getDictionaryAttr(
          {b.getNamedAttr("kind", b.getStringAttr("index")),
           b.getNamedAttr("value", b.getI64IntegerAttr(*step.index))}));
    else
      path.push_back(b.getDictionaryAttr(
          {b.getNamedAttr("kind", b.getStringAttr("field")),
           b.getNamedAttr("name", b.getStringAttr(step.field))}));
  }
  return b.getDictionaryAttr(
      {b.getNamedAttr("ast_path", b.getArrayAttr(path)),
       b.getNamedAttr("location", sourceSpan(b, source.path, node))});
}

LogicalResult Importer::scanImports() {
  llvm::DenseSet<Attribute> seenDependencies;
  for (size_t i = 0; i < source.module.array("body").size(); ++i) {
    AstNode stmt = source.module.item("body", i);
    if (stmt.kind() == "Import") {
      for (size_t j = 0; j < stmt.array("names").size(); ++j) {
        auto alias = stmt.item("names", j);
        StringRef remote = alias.string("name");
        DictionaryAttr provider;
        if (remote != "pycircuit" && remote != "enum") {
          provider = headers.ownerForModule(remote);
          auto closure = headers.interfacesForModule(remote);
          if (!provider || !closure)
            return error() << "namespace import provider is absent from explicit headers";
          if (seenDependencies.insert(provider).second) dependencies.push_back(provider);
          for (Attribute raw : closure) {
            auto dependency = cast<DictionaryAttr>(raw);
            if (seenDependencies.insert(dependency).second) dependencies.push_back(dependency);
          }
        }
        auto rename = dyn_cast_or_null<StringAttr>(alias.get("asname"));
        StringRef name = rename ? rename.getValue() : remote;
        if (names.contains(name))
          return error() << "duplicate or conflicting import binding '" << name
                         << "'";
        names[name] = {{},
                       nullptr,
                       alias,
                       provider,
                       remote.str(),
                       false,
                       BindingCategory::Namespace,
                       remote.str()};
      }
      continue;
    }
    if (stmt.kind() != "ImportFrom")
      continue;
    auto module = dyn_cast_or_null<StringAttr>(stmt.get("module"));
    auto encodedLevel = dyn_cast_or_null<DictionaryAttr>(stmt.get("level"));
    auto level =
        encodedLevel ? encodedLevel.getAs<StringAttr>("integer") : StringAttr();
    if (!module || !level || level.getValue() != "0")
      return error() << "relative imports are unsupported";
    for (size_t j = 0; j < stmt.array("names").size(); ++j) {
      AstNode alias = stmt.item("names", j);
      StringRef remote = alias.string("name");
      auto rename = dyn_cast_or_null<StringAttr>(alias.get("asname"));
      StringRef name = rename ? rename.getValue() : remote;
      if (names.contains(name))
        return error() << "duplicate or conflicting import binding '" << name
                       << "'";
      if ((module.getValue() == "__future__" && remote == "annotations") ||
          (module.getValue() == "typing" && remote == "Annotated")) {
        names[name] = {{},
                       nullptr,
                       alias,
                       {},
                       remote.str(),
                       false,
                       BindingCategory::Other,
                       module.getValue().str()};
        continue;
      }
      if (classifyImportedMarker(module.getValue(), remote) !=
              MarkerKind::None ||
          fixedBitsAliasWidth(module.getValue(), remote) ||
          (module.getValue() == "pycircuit" &&
           llvm::is_contained(ArrayRef<StringRef>{"system", "log", "report", "instance_ref"},
                              remote))) {
        names[name] = {{},
                       nullptr,
                       alias,
                       {},
                       remote.str(),
                       false,
                       BindingCategory::Marker,
                       module.getValue().str()};
        continue;
      }
      if (module.getValue() == "pycircuit" &&
          llvm::is_contained(ArrayRef<StringRef>{"dff", "dffe", "sync_mem",
                                                 "sync_mem_dp", "byte_mem"},
                             remote)) {
        auto builtin = headers.lookupBuiltin(remote);
        if (!builtin || !headers.isTrustedBuiltin(builtin.declaration))
          return error() << "trusted builtin '" << remote << "' is unavailable";
        names[name] = {
            builtin.symbol, builtin.declaration, alias, {}, remote.str(), true};
        continue;
      }
      auto symbol = headers.lookupExport(module.getValue(), remote);
      auto provider = headers.ownerForModule(module.getValue());
      Operation *declaration =
          symbol ? headers.lookupDeclaration(symbol) : nullptr;
      // A SAC interface publishes its module as `sac.module.import`.
      bool structuredModule =
          declaration &&
          declaration->getName().getStringRef() == "sac.module.import";
      if (!symbol || !provider ||
          (!structuredModule &&
           !isa_and_nonnull<ac::ModuleImportOp, ac::StructOp, ac::EnumOp,
                            ac::ConstantOp, func::FuncOp>(declaration)))
        return error() << "imported declaration '" << module.getValue() << "."
                       << remote << "' is absent from explicit headers";
      if (auto constant = dyn_cast<ac::ConstantOp>(declaration))
        if (!literalConstantValue(constant)) return failure();
      auto category = isa<ac::ConstantOp>(declaration) ? BindingCategory::Constant
                      : isa<func::FuncOp>(declaration) ? BindingCategory::Helper
                      : isa<ac::EnumOp>(declaration) ? BindingCategory::Enum
                      : isa<ac::StructOp>(declaration)
                          ? BindingCategory::Struct
                          : BindingCategory::Module;
      names[name] = {symbol,       declaration, alias,   provider,
                     remote.str(), false,       category};
      auto closure = headers.interfacesForModule(module.getValue());
      if (!closure)
        return error()
               << "imported provider lacks its admitted interface closure";
      if (seenDependencies.insert(provider).second)
        dependencies.push_back(provider);
      for (Attribute raw : closure) {
        auto dependency = cast<DictionaryAttr>(raw);
        if (seenDependencies.insert(dependency).second)
          dependencies.push_back(dependency);
      }
    }
  }
  llvm::sort(dependencies, [](DictionaryAttr a, DictionaryAttr c) {
    auto packageA = a.getAs<StringAttr>("package").getValue();
    auto packageC = c.getAs<StringAttr>("package").getValue();
    return packageA != packageC ? packageA < packageC
                                : a.getAs<StringAttr>("path").getValue() <
                                      c.getAs<StringAttr>("path").getValue();
  });
  auto rejectShadow = [&](auto &&self, const AstNode &target) -> LogicalResult {
    if (target.kind() == "Name" && names.contains(target.string("id")))
      return error() << "source binding is shadowed at top level: '"
                     << target.string("id") << "'";
    if (target.kind() == "Tuple" || target.kind() == "List")
      for (size_t j = 0; j < target.array("elts").size(); ++j)
        if (failed(self(self, target.item("elts", j))))
          return failure();
    return success();
  };
  for (size_t i = 0; i < source.module.array("body").size(); ++i) {
    auto stmt = source.module.item("body", i);
    if (stmt.kind() == "Assign") {
      for (size_t j = 0; j < stmt.array("targets").size(); ++j)
        if (failed(rejectShadow(rejectShadow, stmt.item("targets", j))))
          return failure();
    } else if (stmt.kind() == "AnnAssign" || stmt.kind() == "AugAssign") {
      if (failed(rejectShadow(rejectShadow, stmt.child("target"))))
        return failure();
    }
  }
  return success();
}

// Source declarations are closed immutable literals, independent of source order.
LogicalResult Importer::scanConstants() {
  for (size_t i = 0; i < source.module.array("body").size(); ++i) {
    auto statement = source.module.item("body", i);
    if (statement.kind() == "AnnAssign" || statement.kind() == "AugAssign")
      return error() << "source constants require a plain literal assignment";
    if (statement.kind() != "Assign") continue;
    auto target = statement.item("targets", 0);
    if (statement.array("targets").size() != 1 || target.kind() != "Name")
      return error() << "source constant requires exactly one Name target";
    StringRef name = target.string("id");
    if (names.contains(name) ||
        llvm::is_contained(ArrayRef<StringRef>{"int", "bool", "tuple", "list",
          "dict", "set", "str", "float", "range", "len", "min", "max",
          "abs", "sum", "all", "any", "enumerate", "zip", "object",
          "type", "bytes", "print", "pyc_clk", "pyc_rst"}, name))
      return error() << "source constant duplicates or shadows a protected binding '"
                     << name << "'";
    auto rhs = statement.child("value");
    bool negate = false;
    bool signedLiteral = rhs.kind() == "UnaryOp";
    if (signedLiteral) {
      StringRef sign = rhs.child("op").kind();
      if (sign != "UAdd" && sign != "USub")
        return error() << "source constant accepts only one Integer literal sign";
      negate = sign == "USub";
      rhs = rhs.child("operand");
    }
    auto value = rhs.kind() == "Constant" ? staticValue(b, rhs.get("value"), error)
                                           : DictionaryAttr();
    if (!value || (signedLiteral && !isa<ac::MathIntAttr>(value.get("value"))))
      return error() << "source constant requires an Integer or Boolean literal";
    if (negate) {
      auto integer = cast<ac::MathIntAttr>(value.get("value"));
      auto negative = ac::detail::evaluateValue(
          ac::detail::ValueOpcode::Neg, {integer}, error);
      if (failed(negative)) return failure();
      value = b.getDictionaryAttr({
          b.getNamedAttr("kind", b.getStringAttr("integer")),
          b.getNamedAttr("value", *negative)});
    }
    auto symbol = FlatSymbolRefAttr::get(b.getContext(), qualify(name));
    b.setInsertionPointToEnd(body->getBody());
    auto declaration = createOp(
        b, statement.location(b.getContext(), source.path),
        ac::ConstantOp::getOperationName(), {}, {},
        {b.getNamedAttr("sym_name", b.getStringAttr(symbol.getValue())),
         b.getNamedAttr("type", b.getDictionaryAttr({
             b.getNamedAttr("kind", value.getAs<StringAttr>("kind"))})),
         b.getNamedAttr("value", value),
         b.getNamedAttr("ac.source_owner", owner),
         b.getNamedAttr("ac.origin", sourceOccurrence(b, symbol, statement)),
         b.getNamedAttr("ac.declaration_role", b.getStringAttr("definition"))});
    if (failed(verify(declaration))) return failure();
    names[name] = {symbol, declaration, statement, {}, name.str(), false,
                   BindingCategory::Constant};
  }
  return success();
}

// Native ConstantOp deliberately supports more StaticType/StaticValue kinds.
// The Python literal binding capability admits only these two closed scalars.
DictionaryAttr Importer::literalConstantValue(ac::ConstantOp declaration) const {
  auto type = declaration->getAttrOfType<DictionaryAttr>("type");
  auto value = declaration->getAttrOfType<DictionaryAttr>("value");
  auto typeKind = type ? type.getAs<StringAttr>("kind") : StringAttr();
  auto valueKind = value ? value.getAs<StringAttr>("kind") : StringAttr();
  if (typeKind && valueKind && typeKind == valueKind &&
      ((typeKind.getValue() == "integer" &&
        isa_and_nonnull<ac::MathIntAttr>(value.get("value"))) ||
       (typeKind.getValue() == "bool" &&
        isa_and_nonnull<BoolAttr>(value.get("value")))))
    return value;
  error() << "source constant binding requires an Integer or Boolean literal: @"
          << declaration.getSymName();
  return {};
}

DictionaryAttr Importer::sourceConstant(const AstNode &node) const {
  if (node.kind() != "Name" && node.kind() != "Attribute") return {};
  auto binding = lookupBinding(node);
  if (!binding || binding->category != BindingCategory::Constant) return {};
  auto declaration = dyn_cast_or_null<ac::ConstantOp>(binding->declaration);
  return declaration ? literalConstantValue(declaration) : DictionaryAttr();
}

LogicalResult Importer::scanNominals() {
  for (size_t i = 0; i < source.module.array("body").size(); ++i) {
    auto node = source.module.item("body", i);
    if (node.kind() != "ClassDef")
      continue;
    bool enumeration = hasDecorator(node, "encoding");
    for (size_t j = 0; j < node.array("bases").size(); ++j)
      enumeration |=
          resolvesMarker(node.item("bases", j), MarkerKind::Enum,
                         [&](const AstNode &n) { return resolveBinding(n); });
    bool record = hasDecorator(node, "struct");
    if (!enumeration && !record)
      continue;
    StringRef name = node.string("name");
    if (names.contains(name))
      return error() << "nominal declaration shadows an existing binding '"
                     << name << "'";
    auto symbol = FlatSymbolRefAttr::get(b.getContext(), qualify(name));
    if (enumeration) {
      auto syntax = readEnumSyntax(
          node, [&](const AstNode &n) { return resolveBinding(n); }, error);
      if (failed(syntax))
        return failure();
      enums[name] = std::move(*syntax);
    } else {
      if (!node.array("bases").empty() || !node.array("keywords").empty())
        return error() << "struct requires a unique name and no inheritance";
      structs[name] = node;
    }
    names[name] = {symbol,
                   nullptr,
                   node,
                   {},
                   name.str(),
                   false,
                   enumeration ? BindingCategory::Enum
                               : BindingCategory::Struct};
  }
  return success();
}

LogicalResult Importer::stageImports() {
  llvm::DenseSet<Attribute> cloned;
  auto retain = [&](Operation *declaration) {
    auto name = SymbolTable::getSymbolName(declaration);
    auto symbol = FlatSymbolRefAttr::get(b.getContext(), name.getValue());
    if (!cloned.insert(symbol).second)
      return;
    if (structuredSource && isa<func::FuncOp>(declaration)) {
      // MLIR requires a visible function symbol for func.call even though the
      // owning definition belongs to another unit.  Publish only an external
      // declaration, retaining the provider's exact signature and contract.
      OperationState external(declaration->getLoc(), "func.func");
      NamedAttrList attrs(declaration->getAttrs());
      attrs.set("ac.declaration_role", b.getStringAttr("import_snapshot"));
      attrs.set("sym_visibility", b.getStringAttr("private"));
      external.addAttributes(attrs.getAttrs());
      external.addRegion();
      body->getBody()->push_back(Operation::create(external));
      return;
    }
    Operation *canonical = headers.lookupDeclaration(symbol);
    Operation *copy = (canonical ? canonical : declaration)->clone();
    copy->setAttr("ac.declaration_role", b.getStringAttr("import_snapshot"));
    body->getBody()->push_back(copy);
  };
  for (auto &entry : names)
    if (entry.second.declaration &&
        (entry.second.provider || entry.second.builtin)) {
      // SAC calls remain symbolic references to the owning unit.  Nominal and
      // constant snapshots stay available to local analysis, but copying a
      // helper definition would create a second definition authority.
      if (structuredSource &&
          (entry.second.declaration->getName().getStringRef() ==
               "sac.module.import" ||
           isa<ac::ModuleImportOp>(entry.second.declaration)))
        continue;
      retain(entry.second.declaration);
    }
  for (auto header : headers.suppliedHeaders()) {
    auto provider = header->getAttrOfType<DictionaryAttr>("ac.source_owner");
    if (!llvm::is_contained(dependencies, provider))
      continue;
    for (Operation &declaration : header.getBody()->getOperations()) {
      if (structuredSource && isa<ac::ModuleImportOp>(declaration))
        continue;
      if (isa<ac::ModuleImportOp, ac::StructOp, ac::EnumOp, ac::ConstantOp, func::FuncOp>(declaration))
        retain(&declaration);
    }
  }
  return success();
}

LogicalResult Importer::stageEnums() {
  for (size_t i = 0; i < source.module.array("body").size(); ++i) {
    auto node = source.module.item("body", i);
    auto found = enums.find(node.string("name"));
    if (node.kind() != "ClassDef" || found == enums.end())
      continue;
    const auto &syntax = found->second;
    auto symbol = names[found->first()].symbol;
    auto integer = [&](const AstNode &value) -> FailureOr<ac::MathIntAttr> {
      auto expression = staticExpr(value, symbol);
      if (failed(expression))
        return failure();
      ac::HardwareAnalysis analysis(*body);
      if (!analysis.isStaticEvaluable(*expression, {}))
        return error()
               << "enum width and codes require closed Integer expressions";
      auto raw = analysis.evaluateStatic(*expression, {}, body->getOperation());
      if (failed(raw))
        return failure();
      auto result = dyn_cast<ac::MathIntAttr>(*raw);
      if (!result)
        return error() << "enum width and codes require mathematical Integer, "
                          "never Boolean";
      return result;
    };
    auto width = integer(syntax.width);
    if (failed(width))
      return failure();
    SmallVector<Attribute> members;
    for (auto [ordinal, member] : llvm::enumerate(syntax.members)) {
      ac::MathIntAttr code;
      if (!member.automatic) {
        auto value = integer(member.value);
        if (failed(value))
          return failure();
        code = *value;
      } else {
        llvm::APInt value(65, ordinal);
        if (syntax.encoding == "gray_sequential")
          value ^= value.lshr(1);
        if (syntax.encoding == "binary_one_hot") {
          if (ordinal >= std::numeric_limits<unsigned>::max() - 1)
            return error() << "enum derived code exceeds common "
                              "arbitrary-precision capacity";
          value =
              llvm::APInt(static_cast<unsigned>(ordinal) + 2, 1).shl(ordinal);
        }
        code = ac::MathIntAttr::get(b.getContext(), llvm::APSInt(value, true));
      }
      members.push_back(b.getDictionaryAttr(
          {b.getNamedAttr("name", b.getStringAttr(member.name)),
           b.getNamedAttr("code", code)}));
    }
    b.setInsertionPointToEnd(body->getBody());
    auto declaration = createOp(
        b, node.location(b.getContext(), source.path),
        ac::EnumOp::getOperationName(), {}, {},
        {b.getNamedAttr("sym_name", b.getStringAttr(symbol.getValue())),
         b.getNamedAttr("width", *width),
         b.getNamedAttr("encoding", b.getStringAttr(syntax.encoding)),
         b.getNamedAttr("members", b.getArrayAttr(members)),
         b.getNamedAttr("ac.source_owner", owner),
         b.getNamedAttr("ac.origin", sourceOccurrence(b, symbol, node)),
         b.getNamedAttr("ac.declaration_role", b.getStringAttr("definition"))});
    if (failed(verify(declaration)))
      return failure();
    names[found->first()].declaration = declaration;
  }
  return success();
}

FailureOr<ac::StaticExprAttr>
Importer::staticExpr(const AstNode &node, FlatSymbolRefAttr ownerSymbol,
                     const llvm::StringMap<Value> *locals, bool recordSource) {
  auto wrap = [&](StringRef kind, ArrayRef<NamedAttribute> payload) {
    SmallVector<NamedAttribute> fields{
        b.getNamedAttr("kind", b.getStringAttr(kind))};
    llvm::append_range(fields, payload);
    if (recordSource) {
      fields.push_back(
          b.getNamedAttr("origin", sourceOccurrence(b, ownerSymbol, node)));
      fields.push_back(
          b.getNamedAttr("location", sourceSpan(b, source.path, node)));
    }
    return ac::StaticExprAttr::get(b.getContext(), b.getDictionaryAttr(fields));
  };
  if (locals && node.kind() == "Name") {
    if (Value value = locals->lookup(node.string("id"))) {
      auto facts = valueInfo(value);
      auto integer = dyn_cast_or_null<ac::MathIntAttr>(facts.closedSourceConstant);
      if (!integer || facts.sourceKind != ac::detail::ValueKind::Integer ||
          fixedValues.contains(value))
        return error() << "a range bound requires a closed Integer value";
      auto literal = b.getDictionaryAttr({
          b.getNamedAttr("kind", b.getStringAttr("integer")),
          b.getNamedAttr("value", integer)});
      NamedAttribute field = b.getNamedAttr("value", literal);
      return wrap("literal", field);
    }
  }
  if (node.kind() == "Constant" || sourceConstant(node)) {
    DictionaryAttr value = node.kind() == "Constant"
                               ? staticValue(b, node.get("value"), error)
                               : sourceConstant(node);
    if (!value)
      return error() << "static literal must be bool or integer";
    NamedAttribute field = b.getNamedAttr("value", value);
    return wrap("literal", ArrayRef<NamedAttribute>{field});
  }
  if (node.kind() == "Name") {
    DictionaryAttr ref = b.getDictionaryAttr(
        {b.getNamedAttr("kind", b.getStringAttr("parameter")),
         b.getNamedAttr("owner", ownerSymbol),
         b.getNamedAttr("name", b.getStringAttr(node.string("id")))});
    NamedAttribute field = b.getNamedAttr("ref", ref);
    return wrap("reference", ArrayRef<NamedAttribute>{field});
  }
  if (node.kind() == "BinOp") {
    StringRef form = node.child("op").kind();
    StringRef opcode = form == "Add"      ? "add"
                       : form == "Sub"    ? "sub"
                       : form == "Mult"   ? "mul"
                       : form == "LShift" ? "shl"
                       : form == "RShift" ? "shr"
                       : form == "BitAnd" ? "and_bits"
                       : form == "BitOr"  ? "or_bits"
                       : form == "BitXor" ? "xor_bits"
                                          : StringRef();
    if (opcode.empty())
      return error() << "unsupported static binary operator";
    auto lhs = staticExpr(node.child("left"), ownerSymbol, locals, recordSource);
    auto rhs = staticExpr(node.child("right"), ownerSymbol, locals, recordSource);
    if (failed(lhs) || failed(rhs))
      return failure();
    SmallVector<NamedAttribute> fields{
        b.getNamedAttr("operator", b.getStringAttr(opcode)),
        b.getNamedAttr("lhs", *lhs), b.getNamedAttr("rhs", *rhs)};
    return wrap("binary", fields);
  }
  return error() << "unsupported static expression '" << node.kind() << "'";
}

FailureOr<Type> Importer::portType(const AstNode &node,
                                   FlatSymbolRefAttr ownerSymbol) {
  auto binding = lookupBinding(node);
  if (binding && (binding->category == BindingCategory::Enum ||
                  binding->category == BindingCategory::Struct)) {
    auto nominal = resolveNominalType(
        node, [&](const AstNode &n) { return resolveBinding(n); }, error);
    if (failed(nominal))
      return failure();
    auto name = b.getStringAttr(nominal->getValue());
    return binding->category == BindingCategory::Enum
               ? Type(ac::EnumType::get(b.getContext(), name))
               : Type(ac::StructType::get(b.getContext(), name));
  }
  if (binding && binding->category == BindingCategory::Marker) {
    if (auto width =
            fixedBitsAliasWidth(binding->importedModule, binding->remote))
      return bits(*width, node, ownerSymbol);
  }
  auto widthType = [&](const AstNode &widthNode) -> FailureOr<Type> {
    if (structuredSource && widthNode.kind() == "Constant") {
      auto value = dyn_cast_or_null<DictionaryAttr>(widthNode.get("value"));
      auto spelling = value ? value.getAs<StringAttr>("integer") : StringAttr();
      if (spelling) {
        auto width = parseStaticInteger(b, spelling, error);
        if (failed(width))
          return failure();
        return Type(ac::BitsType::get(b.getContext(), *width));
      }
    }
    auto width = staticExpr(widthNode, ownerSymbol,
                            /*locals=*/nullptr, /*recordSource=*/!structuredSource);
    if (failed(width))
      return failure();
    if (structuredSource) {
      ac::HardwareAnalysis analysis(*body);
      if (analysis.isStaticEvaluable(*width, {})) {
        auto evaluated =
            analysis.evaluateStatic(*width, {}, body->getOperation());
        if (failed(evaluated))
          return failure();
        auto integer = dyn_cast<ac::MathIntAttr>(*evaluated);
        if (!integer)
          return error() << "bits width must be a static Integer";
        return Type(ac::BitsType::get(b.getContext(), integer));
      }
    }
    return Type(ac::BitsType::get(b.getContext(), *width));
  };
  if (node.kind() == "Subscript" && intrinsic(node.child("value"), "bits"))
    return widthType(node.child("slice"));
  if (node.kind() == "Subscript" && intrinsic(node.child("value"), "table")) {
    auto tuple = node.child("slice");
    if (tuple.kind() != "Tuple" || tuple.array("elts").size() != 2)
      return error() << "table requires one extent and a scalar element type";
    auto elementNode = tuple.item("elts", 1);
    if (!fixedAnnotation(elementNode) && !nominalAnnotation(elementNode))
      return error() << "table element requires explicitly unsigned bits or "
                        "nominal struct/enum";
    // One Structured Table shape must have the same type everywhere within
    // the module, including input/output annotations and update candidates.
    auto extent = staticExpr(tuple.item("elts", 0), ownerSymbol,
                             /*locals=*/nullptr, /*recordSource=*/!structuredSource);
    auto element = portType(tuple.item("elts", 1), ownerSymbol);
    if (failed(extent) || failed(element))
      return failure();
    if (!isa<ac::BitsType, ac::StructType, ac::EnumType>(*element))
      return error() << "table element must be finite bits, struct or enum";
    return Type(ac::TableType::get(b.getContext(), b.getArrayAttr({*extent}),
                                   *element));
  }
  if (node.kind() == "Name" && node.string("id") == "bool")
    return bits(1, node, ownerSymbol);
  if (node.kind() != "Subscript" || node.child("value").kind() != "Name" ||
      node.child("value").string("id") != "Annotated")
    return error() << "ports require bool or Annotated[int, range(1 << WIDTH)]";
  AstNode tuple = node.child("slice");
  if (tuple.kind() != "Tuple" || tuple.array("elts").size() != 2 ||
      tuple.item("elts", 0).kind() != "Name" ||
      tuple.item("elts", 0).string("id") != "int")
    return error() << "Annotated port requires int and one range";
  AstNode range = tuple.item("elts", 1);
  if (range.kind() != "Call" || range.child("func").kind() != "Name" ||
      range.child("func").string("id") != "range" ||
      range.array("args").size() != 1 || !range.array("keywords").empty())
    return error() << "integer port requires one power-of-two range bound";
  AstNode bound = range.item("args", 0);
  // Retain symbolic widths as source expressions. A parameter default is not
  // evidence for every actual binding of the module.
  if (bound.kind() == "BinOp" && bound.child("op").kind() == "LShift") {
    auto lhs =
        dyn_cast_or_null<DictionaryAttr>(bound.child("left").get("value"));
    auto one = lhs ? lhs.getAs<StringAttr>("integer") : StringAttr();
    if (bound.child("left").kind() == "Constant" && one &&
        one.getValue() == "1")
      return widthType(bound.child("right"));
  }
  // Every other spelling goes through the existing static evaluator. Infer
  // the exact width only from a closed mathematical value, never an AST recipe
  // or a runtime range. The resulting Integer domain remains [0, 2**width).
  auto expression = staticExpr(bound, ownerSymbol);
  if (failed(expression))
    return failure();
  ac::HardwareAnalysis analysis(*body);
  if (!analysis.isStaticEvaluable(*expression, {}))
    return error() << "integer port range requires a closed power-of-two bound "
                      "or symbolic 1 << WIDTH";
  auto evaluated =
      analysis.evaluateStatic(*expression, {}, body->getOperation());
  if (failed(evaluated))
    return failure();
  auto integer = dyn_cast<ac::MathIntAttr>(*evaluated);
  if (!integer)
    return error()
           << "integer port range bound must be an Integer, not Boolean";
  llvm::APSInt value(integer.getCanonicalValue());
  if (value.isNegative() || !value.isPowerOf2() || value == 1)
    return error() << "integer port range must be a power of two with positive "
                      "hardware width";
  return internalBits(value.getActiveBits() - 1, bound, ownerSymbol);
}

LogicalResult Importer::readReturnContract(ModuleDecl &result,
    const AstNode &returns, llvm::StringSet<> &seen, bool allowScalar) {
  result.outputs.clear();
  std::optional<Import> returnBinding;
  if (returns)
    returnBinding = lookupBinding(returns);
  if (!returns) {
    result.returnShape = result.transactionEffects ? ReturnShape::None : ReturnShape::Mapping;
  } else if (returns.kind() == "Constant" &&
             isa<UnitAttr>(returns.get("value"))) {
    result.returnShape = ReturnShape::None;
  } else if (returns.kind() == "Subscript" &&
             returns.child("value").kind() == "Name" &&
             returns.child("value").string("id") == "tuple") {
    bool shadowed = names.contains("tuple") || structs.contains("tuple") ||
                    behavioralRules.contains("tuple") ||
                    lexicallyShadowed(returns.child("value"), "tuple");
    for (size_t i = 0; i < source.module.array("body").size(); ++i) {
      auto declaration = source.module.item("body", i);
      if ((declaration.kind() == "FunctionDef" ||
           declaration.kind() == "ClassDef") &&
          declaration.string("name") == "tuple")
        shadowed = true;
    }
    if (shadowed)
      return error() << (allowScalar ? "callable" : "module")
                     << " tuple return requires unshadowed builtin tuple";
    AstNode elements = returns.child("slice");
    size_t arity = elements.kind() == "Tuple" ? elements.array("elts").size() : 1;
    if (!arity)
      return error() << (allowScalar ? "callable" : "module")
                     << " tuple return requires nonempty fixed arity";
    result.returnShape = ReturnShape::Tuple;
    for (size_t i = 0; i < arity; ++i) {
      AstNode element = elements.kind() == "Tuple" ? elements.item("elts", i)
                                                  : elements;
      auto type = portType(element, result.symbol);
      if (failed(type))
        return failure();
      std::string resultName = "result_" + std::to_string(i);
      unsigned collision = 1;
      while (seen.contains(resultName))
        resultName = "result_" + std::to_string(i) + "_" +
                     std::to_string(collision++);
      seen.insert(resultName);
      result.outputs.push_back({resultName, *type, element,
                                annotationKind(element),
                                fixedAnnotation(element)});
    }
  } else if (returnBinding &&
             returnBinding->category == BindingCategory::Struct) {
    auto type = portType(returns, result.symbol);
    if (failed(type))
      return failure();
    std::string resultName = "result";
    unsigned ordinal = 1;
    while (seen.contains(resultName))
      resultName = "result_" + std::to_string(ordinal++);
    seen.insert(resultName);
    result.returnShape = ReturnShape::Struct;
    result.outputs.push_back({resultName, *type, returns, {}, false});
  } else if (allowScalar && returns.kind() != "Dict") {
    auto type = portType(returns, result.symbol);
    if (failed(type)) return failure();
    result.returnShape = ReturnShape::Struct;
    std::string resultName = "result";
    unsigned ordinal = 1;
    while (seen.contains(resultName))
      resultName = "result_" + std::to_string(ordinal++);
    seen.insert(resultName);
    result.outputs.push_back({resultName, *type, returns,
                              annotationKind(returns), fixedAnnotation(returns)});
  } else {
    if (returns.kind() != "Dict" ||
        returns.array("keys").size() != returns.array("values").size())
      return error() << "module return annotation requires a named mapping or "
                        "nominal struct/enum or fixed tuple";
    for (size_t i = 0; i < returns.array("keys").size(); ++i) {
      AstNode key = returns.item("keys", i);
      auto name = key.kind() == "Constant"
                      ? dyn_cast_or_null<StringAttr>(key.get("value"))
                      : StringAttr();
      if (!name || !seen.insert(name.getValue()).second)
        return error() << "output names must be unique strings";
      auto type = portType(returns.item("values", i), result.symbol);
      if (failed(type))
        return failure();
      result.outputs.push_back({name.getValue().str(), *type,
                                returns.item("values", i),
                                annotationKind(returns.item("values", i)),
                                fixedAnnotation(returns.item("values", i))});
    }
  }
  return success();
}

FailureOr<ModuleDecl> Importer::signature(const AstNode &node) {
  ModuleDecl result;
  for (size_t i = 0; i < node.array("decorator_list").size(); ++i) {
    auto decorator = node.item("decorator_list", i);
    if (decorator.kind() != "Call" ||
        !intrinsic(decorator.child("func"), "module")) continue;
    if (!decorator.array("args").empty() ||
        decorator.array("keywords").size() != 1 ||
        decorator.item("keywords", 0).string("arg") != "execution")
      return error() << "@module accepts only an execution=literal model contract";
    auto contract = decorator.item("keywords", 0).child("value");
    if (contract.kind() != "Dict" ||
        contract.array("keys").size() != contract.array("values").size())
      return error() << "execution model contract must be a literal dictionary";
    SmallVector<NamedAttribute> fields;
    llvm::StringSet<> seen;
    for (size_t j = 0; j < contract.array("keys").size(); ++j) {
      auto key = dyn_cast_or_null<StringAttr>(contract.item("keys", j).get("value"));
      auto value = contract.item("values", j).get("value");
      if (auto encoded = dyn_cast_or_null<DictionaryAttr>(value)) {
        auto text = encoded.getAs<StringAttr>("integer");
        uint64_t scalar = 0;
        if (!text || encoded.size() != 1 || text.getValue().getAsInteger(10, scalar) || scalar > 65535)
          return error() << "execution integers require a finite nonnegative literal";
        value = b.getI64IntegerAttr(scalar);
      }
      if (auto integer = dyn_cast_or_null<ac::MathIntAttr>(value)) {
        uint64_t scalar = 0;
        if (integer.getValue().getValue().getAsInteger(10, scalar) || scalar > 65535)
          return error() << "execution integer exceeds the finite model contract";
        value = b.getI64IntegerAttr(scalar);
      }
      if (!key || !seen.insert(key.getValue()).second ||
          (!isa_and_nonnull<StringAttr>(value) && !isa_and_nonnull<IntegerAttr>(value)))
        return error() << "execution fields require unique literal keys and string/integer values";
      fields.push_back(b.getNamedAttr(key.getValue(), value));
    }
    result.executionModel = b.getDictionaryAttr(fields);
  }
  result.system = hasDecorator(node, "system");
  result.methodOwner = methodOwnerNames.contains(node.string("name"));
  result.transactionEffects =
      result.methodOwner || transactionModuleNames.contains(node.string("name"));
  result.node = node;
  result.symbol =
      FlatSymbolRefAttr::get(b.getContext(), qualify(node.string("name")));
  if (result.system) {
    if (node.array("decorator_list").size() != 1)
      return error() << "@system requires exactly one bound decorator";
    auto decorator = node.item("decorator_list", 0);
    if (decorator.kind() == "Call") {
      if (!decorator.array("args").empty() ||
          decorator.array("keywords").size() > 1)
        return error()
               << "@system accepts only samples=static clock/reset rows";
      if (!decorator.array("keywords").empty()) {
        auto keyword = decorator.item("keywords", 0);
        if (keyword.string("arg") != "samples")
          return error() << "@system accepts only the samples keyword";
        auto sequence = keyword.child("value");
        auto elements = sequence.array("elts");
        uint64_t count = elements ? elements.size() : 0;
        if ((sequence.kind() != "Tuple" && sequence.kind() != "List") || !count)
          return error() << "System samples require a nonempty finite literal "
                            "sequence";
        // Pay for every row, cell and stored character before allocating the
        // row vector or inspecting nested cell syntax.
        TableQueryCharge charge;
        std::string reason;
        if (!TableQueryBudget::addProduct(charge, TableQueryResource::Work,
                                          count, 8) ||
            !TableQueryBudget::addProduct(charge, TableQueryResource::Slots,
                                          count, 3) ||
            !TableQueryBudget::addProduct(
                charge, TableQueryResource::ConstantBytes, count, 2) ||
            !queryBudget.reserve(charge, reason))
          return error() << "System samples budget exceeded: " << reason;
        SmallVector<Attribute> rows;
        rows.reserve(count);
        for (uint64_t index = 0; index < count; ++index) {
          auto row = sequence.item("elts", index);
          if ((row.kind() != "Tuple" && row.kind() != "List") ||
              row.array("elts").size() != 2)
            return error()
                   << "each System sample requires exactly clock and reset";
          char encoded[2];
          for (unsigned cellIndex = 0; cellIndex < 2; ++cellIndex) {
            auto cell = row.item("elts", cellIndex);
            auto integer =
                mlir::dyn_cast_or_null<DictionaryAttr>(cell.get("value"));
            auto spelling =
                integer ? integer.getAs<StringAttr>("integer") : StringAttr();
            if (cell.kind() == "Constant" && spelling &&
                (spelling.getValue() == "0" || spelling.getValue() == "1")) {
              encoded[cellIndex] = spelling.getValue().front();
            } else if (cell.kind() == "Call" &&
                       intrinsic(cell.child("func"), "four_state")) {
              auto pattern = fourStatePattern(cell);
              if (failed(pattern))
                return failure();
              if (pattern->size() != 1)
                return error()
                       << "System clock/reset samples require width one";
              char bit = pattern->front();
              encoded[cellIndex] = bit == 'X' ? 'x' : bit == 'Z' ? 'z' : bit;
            } else {
              return error() << "System samples require literal 0/1 or one-bit "
                                "four_state";
            }
          }
          rows.push_back(b.getStringAttr(StringRef(encoded, 2)));
        }
        result.systemSamples = b.getDictionaryAttr(
            {b.getNamedAttr("rows", b.getArrayAttr(rows)),
             b.getNamedAttr("origin",
                            sourceOccurrence(b, result.symbol, decorator)),
             b.getNamedAttr("location",
                            sourceSpan(b, source.path, decorator))});
      }
    }
  }
  AstNode args = node.child("args");
  if (result.system &&
      (!args.array("posonlyargs").empty() || !args.array("args").empty() ||
       !args.array("kwonlyargs").empty() || args.child("vararg") ||
       args.child("kwarg") || !args.array("defaults").empty() ||
       !args.array("kw_defaults").empty()))
    return error() << "@system is closed and cannot declare authored inputs or "
                      "static parameters";
  if (!args.array("posonlyargs").empty() || args.child("vararg") ||
      args.child("kwarg") || !args.array("defaults").empty())
    return error() << "module inputs are required ordinary arguments";
  llvm::StringSet<> seen;
  SmallVector<Attribute> references;
  for (size_t i = 0; i < args.array("args").size(); ++i) {
    AstNode arg = args.item("args", i);
    if (names.contains(arg.string("arg")) ||
        behavioralRules.contains(arg.string("arg")))
      return error()
             << "module input shadows a source declaration or namespace";
    if (!seen.insert(arg.string("arg")).second || !arg.child("annotation"))
      return error() << "module input requires a unique name and annotation";
    FlatSymbolRefAttr referenceModule;
    auto annotation = arg.child("annotation");
    if (auto binding = lookupBinding(annotation);
        binding && binding->category == BindingCategory::Module)
      referenceModule = binding->symbol;
    if (!referenceModule && annotation.kind() == "Name")
      for (size_t j = 0; j < source.module.array("body").size(); ++j) {
        auto declaration = source.module.item("body", j);
        if (declaration.kind() == "FunctionDef" && hasDecorator(declaration, "module") &&
            declaration.string("name") == annotation.string("id"))
          referenceModule = FlatSymbolRefAttr::get(b.getContext(), qualify(declaration.string("name")));
      }
    if (referenceModule) {
      references.push_back(b.getDictionaryAttr({
          b.getNamedAttr("name", b.getStringAttr(arg.string("arg"))),
          b.getNamedAttr("callee", referenceModule),
          b.getNamedAttr("position", b.getI64IntegerAttr(i))}));
      continue;
    }
    auto type = portType(arg.child("annotation"), result.symbol);
    if (failed(type))
      return failure();
    result.inputs.push_back({arg.string("arg").str(), *type, arg,
                             annotationKind(arg.child("annotation")),
                             fixedAnnotation(arg.child("annotation"))});
  }
  if (args.array("kwonlyargs").size() != args.array("kw_defaults").size())
    return error() << "malformed keyword-only static parameters";
  for (size_t i = 0; i < args.array("kwonlyargs").size(); ++i) {
    AstNode arg = args.item("kwonlyargs", i);
    AstNode type = arg.child("annotation");
    if (names.contains(arg.string("arg")))
      return error()
             << "static parameter shadows a source declaration or namespace";
    if (!seen.insert(arg.string("arg")).second || type.kind() != "Name" ||
        type.string("id") != "int")
      return error() << "static parameters require unique keyword-only int "
                        "declarations";
    AstNode value = args.item("kw_defaults", i);
    result.parameters.push_back(
        {arg.string("arg").str(), arg,
         value ? std::optional<AstNode>(value) : std::nullopt});
  }
  if (!references.empty()) result.transactionEffects = true;
  AstNode returns = node.child("returns");
  if (result.system && returns)
    return error() << "@system cannot declare a result";
  if (!result.system && !returns && !result.transactionEffects)
    return error() << "module requires a return annotation";
  if (failed(readReturnContract(result, returns, seen, true)))
    return failure();
  for (size_t i = 0; i < node.array("body").size(); ++i) {
    auto stmt = node.item("body", i);
    if (stmt.kind() == "AnnAssign" ||
        (stmt.kind() == "Assign" && stmt.child("value").kind() == "Call" &&
         stmt.child("value").child("func").kind() == "Subscript" &&
         intrinsic(stmt.child("value").child("func").child("value"), "table")))
      result.persistent = true;
  }
  result.references = b.getArrayAttr(references);
  result.sourceInputCount = result.inputs.size();
  result.behavioral =
      result.persistent || result.returnShape != ReturnShape::Mapping ||
      result.methodOwner;
  for (size_t i = 0; i < node.array("body").size(); ++i) {
    auto stmt = node.item("body", i);
    auto call = stmt.child("value");
    if (stmt.kind() == "Return" && call.kind() == "Call" &&
        call.child("func").kind() == "Name" &&
        behavioralRules.contains(call.child("func").string("id")))
      result.behavioral = true;
  }
  SmallVector<Type> inputs, outputs;
  for (const Port &port : result.inputs)
    inputs.push_back(port.type);
  for (const Port &port : result.outputs)
    outputs.push_back(port.type);
  result.type = FunctionType::get(b.getContext(), inputs, outputs);
  return result;
}

LogicalResult Importer::scanModules() {
  for (size_t i = 0; i < source.module.array("body").size(); ++i) {
    auto stmt = source.module.item("body", i);
    if (stmt.kind() == "FunctionDef" && hasDecorator(stmt, "rule")) {
      if (behavioralRules.contains(stmt.string("name")) ||
          names.contains(stmt.string("name")) ||
          structs.contains(stmt.string("name")) ||
          names.contains(stmt.string("name")))
        return error() << "duplicate rule name";
      behavioralRules[stmt.string("name")] = stmt;
    }
  }
  if (failed(scanValueHelpers()) || failed(scanSourceCallables()))
    return failure();
  for (size_t i = 0; i < source.module.array("body").size(); ++i) {
    AstNode stmt = source.module.item("body", i);
    if (docstring(stmt) || stmt.kind() == "ImportFrom" ||
        stmt.kind() == "Import" || stmt.kind() == "Assign" ||
        (stmt.kind() == "ClassDef" && (structs.contains(stmt.string("name")) ||
                                       enums.contains(stmt.string("name")))))
      continue;
    if (stmt.kind() == "FunctionDef" && (hasDecorator(stmt, "rule") ||
        stmt.array("decorator_list").empty())) {
      continue;
    }
    if (stmt.kind() != "FunctionDef" ||
        (!hasDecorator(stmt, "module") && !hasDecorator(stmt, "system")))
      return error()
             << "source top level supports imports, @module, and @system "
                "definitions";
    auto parsed = signature(stmt);
    if (failed(parsed))
      return failure();
    StringRef name = stmt.string("name");
    if (names.contains(name) || local.contains(name) ||
        structs.contains(name) || behavioralRules.contains(name) ||
        names.contains(name))
      return error() << "module name is duplicated";
    local[name] = modules.size();
    names[name] = {parsed->symbol, nullptr, stmt, {}, name.str(), false};
    modules.push_back(std::move(*parsed));
  }
  return success();
}

ArrayAttr portNames(OpBuilder &b, ArrayRef<Port> ports) {
  SmallVector<Attribute> result;
  for (const Port &port : ports)
    result.push_back(b.getStringAttr(port.name));
  return b.getArrayAttr(result);
}

FailureOr<DictionaryAttr>
Importer::moduleSignatureAttrs(const ModuleDecl &target) {
  SmallVector<Attribute> parameters;
  for (const Parameter &parameter : target.parameters) {
    ac::StaticExprAttr defaultValue;
    if (parameter.value) {
      auto value = staticExpr(*parameter.value, target.symbol,
                              /*locals=*/nullptr, /*recordSource=*/!structuredSource);
      if (failed(value))
        return failure();
      defaultValue = *value;
    }
    parameters.push_back(
        ac::getStaticParameterAttr(b, parameter.name, defaultValue));
  }
  SmallVector<NamedAttribute> attrs{
      b.getNamedAttr("sym_name", b.getStringAttr(target.symbol.getValue())),
      b.getNamedAttr("parameters", b.getArrayAttr(parameters)),
      b.getNamedAttr("type_parameters", b.getArrayAttr({})),
      b.getNamedAttr("function_type", TypeAttr::get(target.type)),
      b.getNamedAttr("input_names", portNames(b, target.inputs)),
      b.getNamedAttr("output_names", portNames(b, target.outputs))};
  llvm::append_range(attrs, target.sourceCallAttrs);
  if (target.executionModel)
    attrs.push_back(b.getNamedAttr("ac.execution_model", target.executionModel));
  if (target.references && !target.references.empty())
    attrs.push_back(b.getNamedAttr("ac.reference_parameters", target.references));
  if (target.system)
    attrs.push_back(b.getNamedAttr("ac.root_kind", b.getStringAttr("system")));
  if (target.systemSamples)
    attrs.push_back(b.getNamedAttr("ac.system_samples", target.systemSamples));
  return b.getDictionaryAttr(attrs);
}

FailureOr<SmallVector<Attribute>>
Importer::bindParameters(DictionaryAttr calleeAttrs, const AstNode &call,
                         FlatSymbolRefAttr parent, bool directCall) {
  ArrayAttr formals = calleeAttrs.getAs<ArrayAttr>("parameters");
  SmallVector<std::optional<Attribute>> values(formals.size());
  if (!directCall && !call.array("args").empty())
    return error() << "instance parameters are keyword-only";
  for (size_t i = 0; i < call.array("keywords").size(); ++i) {
    AstNode kw = call.item("keywords", i);
    auto name = dyn_cast_or_null<StringAttr>(kw.get("arg"));
    auto typeFormals = calleeAttrs.getAs<ArrayAttr>("type_parameters");
    if (name && typeFormals && llvm::is_contained(typeFormals, name))
      continue;
    if (directCall && name) {
      auto references = calleeAttrs.getAs<ArrayAttr>("ac.reference_parameters");
      if (references && llvm::any_of(references, [&](Attribute raw) {
            return cast<DictionaryAttr>(raw).getAs<StringAttr>("name") == name;
          })) continue;
      auto hardware = calleeAttrs.getAs<ArrayAttr>("ac.parameters");
      if (hardware && llvm::any_of(hardware, [&](Attribute raw) {
            return cast<DictionaryAttr>(raw).getAs<StringAttr>("name") == name;
          }))
        continue;
    }
    size_t ordinal = formals.size();
    for (size_t j = 0; name && j < formals.size(); ++j)
      if (cast<DictionaryAttr>(formals[j])
              .getAs<StringAttr>("name")
              .getValue() == name.getValue())
        ordinal = j;
    if (ordinal == formals.size() || values[ordinal])
      return error() << "unknown or repeated instance parameter";
    auto value = staticExpr(kw.child("value"), parent,
                            /*locals=*/nullptr, /*recordSource=*/!structuredSource);
    if (failed(value))
      return failure();
    values[ordinal] = *value;
  }
  SmallVector<Attribute> result;
  for (size_t i = 0; i < formals.size(); ++i) {
    if (values[i])
      result.push_back(*values[i]);
    else {
      auto value =
          cast<DictionaryAttr>(formals[i]).getAs<ac::StaticExprAttr>("default");
      if (!value)
        return error() << "missing required instance parameter";
      // Defaults belong to the provider. Substitute earlier parameter actuals
      // here before the completed list is used as caller-scoped instance args.
      result.push_back(substituteParameterAttribute(value, calleeAttrs, result,
                                                     {}));
    }
  }
  return result;
}

FailureOr<SmallVector<Attribute>>
Importer::bindTypeArguments(DictionaryAttr calleeAttrs, const AstNode &call,
                            FlatSymbolRefAttr parent) {
  auto formals = calleeAttrs.getAs<ArrayAttr>("type_parameters");
  if (!formals)
    return error() << "callee has no type parameter declaration";
  SmallVector<Attribute> values(formals.size());
  for (size_t i = 0; i < call.array("keywords").size(); ++i) {
    AstNode keyword = call.item("keywords", i);
    auto name = dyn_cast_or_null<StringAttr>(keyword.get("arg"));
    for (size_t j = 0; name && j < formals.size(); ++j) {
      if (formals[j] != name)
        continue;
      if (values[j])
        return error() << "repeated instance type argument";
      auto type = portType(keyword.child("value"), parent);
      if (failed(type))
        return failure();
      values[j] = TypeAttr::get(*type);
    }
  }
  for (Attribute value : values)
    if (!value)
      return error() << "missing required instance type argument";
  return values;
}

Attribute Importer::substituteParameterAttribute(
    Attribute value, DictionaryAttr calleeAttrs, ArrayRef<Attribute> actuals,
    ArrayRef<Attribute> typeActuals) {
  ArrayAttr formals = calleeAttrs.getAs<ArrayAttr>("parameters");
  llvm::StringMap<ac::StaticExprAttr> replacements;
  for (size_t i = 0; i < actuals.size(); ++i)
    replacements[cast<DictionaryAttr>(formals[i])
                     .getAs<StringAttr>("name")
                     .getValue()] = cast<ac::StaticExprAttr>(actuals[i]);
  auto rewrite = [&](auto &&self, Attribute value) -> Attribute {
    if (auto expression = dyn_cast<ac::StaticExprAttr>(value)) {
      DictionaryAttr tree = expression.getTree();
      auto kind = tree.getAs<StringAttr>("kind");
      auto ref = tree.getAs<DictionaryAttr>("ref");
      if (kind && kind.getValue() == "reference" && ref &&
          ref.getAs<StringAttr>("kind") &&
          ref.getAs<StringAttr>("kind").getValue() == "parameter" &&
          ref.getAs<FlatSymbolRefAttr>("owner") &&
          calleeAttrs.getAs<StringAttr>("sym_name") &&
          ref.getAs<FlatSymbolRefAttr>("owner").getValue() ==
              calleeAttrs.getAs<StringAttr>("sym_name").getValue()) {
        auto found =
            replacements.find(ref.getAs<StringAttr>("name").getValue());
        if (found != replacements.end())
          return found->second;
      }
      SmallVector<NamedAttribute> fields;
      for (NamedAttribute field : tree)
        fields.push_back(
            b.getNamedAttr(field.getName(), self(self, field.getValue())));
      return ac::StaticExprAttr::get(b.getContext(),
                                     b.getDictionaryAttr(fields));
    }
    if (auto typeAttr = dyn_cast<TypeAttr>(value)) {
      if (auto parameter = dyn_cast<ac::TypeParamType>(typeAttr.getValue())) {
        auto formals = calleeAttrs.getAs<ArrayAttr>("type_parameters");
        for (auto [index, formal] : llvm::enumerate(formals))
          if (formal == parameter.getName() && index < typeActuals.size())
            return typeActuals[index];
      }
      return value;
    }
    if (auto dictionary = dyn_cast<DictionaryAttr>(value)) {
      SmallVector<NamedAttribute> fields;
      for (NamedAttribute field : dictionary)
        fields.push_back(
            b.getNamedAttr(field.getName(), self(self, field.getValue())));
      return b.getDictionaryAttr(fields);
    }
    if (auto array = dyn_cast<ArrayAttr>(value)) {
      SmallVector<Attribute> elements;
      for (Attribute element : array)
        elements.push_back(self(self, element));
      return b.getArrayAttr(elements);
    }
    return value;
  };
  return rewrite(rewrite, value);
}

FailureOr<Type> Importer::substitute(Type type, DictionaryAttr calleeAttrs,
                                   ArrayRef<Attribute> actuals,
                                   ArrayRef<Attribute> typeActuals) {
  if (auto signature = dyn_cast<FunctionType>(type); structuredSource && signature) {
    SmallVector<Type> specialized(signature.getInputs());
    llvm::append_range(specialized, signature.getResults());
    for (Type &entry : specialized) {
      auto bound = substitute(entry, calleeAttrs, actuals, typeActuals);
      if (failed(bound))
        return failure();
      entry = *bound;
    }
    ArrayRef<Type> types = specialized;
    unsigned inputCount = signature.getNumInputs();
    return Type(FunctionType::get(b.getContext(), types.take_front(inputCount),
                                  types.drop_front(inputCount)));
  }
  if (auto parameter = dyn_cast<ac::TypeParamType>(type)) {
    auto formals = calleeAttrs.getAs<ArrayAttr>("type_parameters");
    for (auto [index, formal] : llvm::enumerate(formals))
      if (formal == parameter.getName() && index < typeActuals.size())
        return cast<TypeAttr>(typeActuals[index]).getValue();
    return error() << "unbound instance type parameter";
  }
  if (auto table = dyn_cast<ac::TableType>(type)) {
    auto element = substitute(table.getElementType(), calleeAttrs, actuals, typeActuals);
    if (failed(element)) return failure();
    auto shape = cast<ArrayAttr>(substituteParameterAttribute(
        table.getShape(), calleeAttrs, actuals, typeActuals));
    return Type(ac::TableType::get(b.getContext(), shape, *element));
  }
  auto bits = dyn_cast<ac::BitsType>(type);
  if (!bits || isa<ac::MathIntAttr>(bits.getWidthSpec()))
    return type;
  auto bound = ac::BitsType::get(
      b.getContext(), cast<ac::StaticExprAttr>(substituteParameterAttribute(
                          bits.getWidth(), calleeAttrs, actuals, typeActuals)));
  if (!structuredSource)
    return Type(bound);
  if (auto literal = bound.getLiteralWidth())
    return Type(ac::BitsType::get(b.getContext(), literal));
  ac::HardwareAnalysis analysis(*body);
  if (analysis.isStaticEvaluable(bound.getWidth(), {})) {
    auto width = analysis.evaluateStatic(bound.getWidth(), {}, body->getOperation());
    if (failed(width))
      return failure();
    auto integer = dyn_cast<ac::MathIntAttr>(*width);
    if (!integer)
      return error() << "specialized Bits width requires a static Integer";
    return Type(ac::BitsType::get(b.getContext(), integer));
  }
  return Type(bound);
}

LogicalResult Importer::normalizeFixedIntegerPeer(
    Value &lhs, Value &rhs, const AstNode &node, OpBuilder &at,
    FlatSymbolRefAttr symbol, bool requireClosed) {
  bool lhsFixed = fixedValues.contains(lhs);
  bool rhsFixed = fixedValues.contains(rhs);
  if (lhsFixed == rhsFixed)
    return success();
  Value &peer = lhsFixed ? rhs : lhs;
  if (valueInfo(peer).sourceKind != ac::detail::ValueKind::Integer)
    return success();
  if (requireClosed) {
    auto choice = sourceChoice(peer, node);
    if (failed(choice))
      return failure();
    if (!choice->constant ||
        !isa<ac::MathIntAttr>(choice->constant->value)) {
      // Typed source loops have one SSA induction bridge before normalization
      // expands their closed range. It is exact on each iteration, but is not
      // one constant that can be attached to the whole loop body.
      Value origin = originalCaptures.lookup(peer);
      if (!origin)
        origin = peer;
      auto index = origin.getDefiningOp<ac::SourceIndexOp>();
      auto argument = index ? dyn_cast<BlockArgument>(index.getInput())
                            : BlockArgument();
      auto loop = argument
                      ? dyn_cast<scf::ForOp>(argument.getOwner()->getParentOp())
                      : scf::ForOp();
      if (!loop || loop.getInductionVar() != argument ||
          !loop.getLowerBound().getDefiningOp<arith::ConstantIndexOp>() ||
          !loop.getUpperBound().getDefiningOp<arith::ConstantIndexOp>() ||
          !loop.getStep().getDefiningOp<arith::ConstantIndexOp>())
        return success();
    }
  }
  // Prove the destination range before giving this use fixed authority. The
  // original Integer value and any saved aliases keep their source facts.
  auto converted = unsignedBoundary(peer, (lhsFixed ? lhs : rhs).getType(),
                                    node, at, symbol);
  if (failed(converted))
    return failure();
  peer = *converted;
  return success();
}

bool Importer::isLiveStructuredOrdinal(Value value, const AstNode &site) const {
  return !fixedValues.contains(value) && site.kind() == "Name" &&
         llvm::is_contained(structuredInductions,
                            std::pair(site.string("id"), value));
}

FailureOr<Value>
Importer::fixedUnsignedShift(Value input, const llvm::APSInt &count,
                             StringRef opcode, const AstNode &node,
                             OpBuilder &at, FlatSymbolRefAttr symbol) {
  auto loc = node.location(b.getContext(), source.path);
  if (!isa<ac::BitsType>(input.getType()) || !fixedValues.contains(input) ||
      valueInfo(input).sourceKind == ac::detail::ValueKind::Boolean)
    return mlir::emitError(loc)
           << "unsigned shift requires explicitly unsigned fixed bits";

  ac::HardwareAnalysis analysis(*body);
  auto width = analysis.getPackedWidth(input.getType(), {},
                                       at.getInsertionBlock()->getParentOp());
  if (failed(width))
    return failure();
  if (!*width)
    return mlir::emitError(loc)
           << "unsigned shift requires a positive resolved input width";

  // Bound the full static count before converting or encoding it. Keeping the
  // original input in the binary operation preserves validation and dependency
  // checking even when every bit is shifted out.
  uint64_t amount =
      llvm::APSInt::compareValues(count, llvm::APSInt::getUnsigned(*width)) >= 0
          ? *width
          : count.getZExtValue();
  auto knownCount =
      createOp(at, loc, ac::BitsConstantOp::getOperationName(), {},
               TypeRange{input.getType()},
               {at.getNamedAttr("value",
                                bitsConstantLiteral(amount, node, symbol))})
          ->getResult(0);
  auto result = createOp(at, loc, ac::BitsBinaryOp::getOperationName(),
                         {input, knownCount}, TypeRange{input.getType()},
                         {at.getNamedAttr("opcode", at.getStringAttr(opcode))})
                    ->getResult(0);
  fixedValues.insert(result);
  return result;
}

FailureOr<Value>
Importer::fixedUnsignedShift(Value input, Value count, StringRef opcode,
                             const AstNode &node, const AstNode &inputSite,
                             const AstNode &countSite, OpBuilder &at,
                             FlatSymbolRefAttr symbol) {
  auto loc = node.location(b.getContext(), source.path);
  for (Value operand : {input, count})
    if (!isa<ac::BitsType>(operand.getType()) ||
        !fixedValues.contains(operand) ||
        valueInfo(operand).sourceKind == ac::detail::ValueKind::Boolean)
      return mlir::emitError(loc)
             << "runtime unsigned shift requires authoritative fixed Bits "
                "operands";

  ac::HardwareAnalysis analysis(*body);
  Operation *owner = at.getInsertionBlock()->getParentOp();
  auto inputWidth = analysis.getPackedWidth(input.getType(), {}, owner);
  auto countWidth = analysis.getPackedWidth(count.getType(), {}, owner);
  if (failed(inputWidth) || failed(countWidth))
    return failure();
  if (!*inputWidth || !*countWidth)
    return mlir::emitError(loc)
           << "runtime unsigned shift requires positive resolved widths";

  // The existing binary op has equal-width operands. Widen rather than truncate
  // a count: high count bits and X/Z must still determine the shift result.
  Type common = *inputWidth >= *countWidth ? input.getType() : count.getType();
  auto value = unsignedBoundary(input, common, inputSite, at, symbol);
  auto amount = unsignedBoundary(count, common, countSite, at, symbol);
  if (failed(value) || failed(amount))
    return failure();
  Value result =
      createOp(at, loc, ac::BitsBinaryOp::getOperationName(), {*value, *amount},
               TypeRange{common},
               {at.getNamedAttr("opcode", at.getStringAttr(opcode))})
          ->getResult(0);
  if (*countWidth > *inputWidth)
    result =
        createOp(at, loc, ac::BitsExtractOp::getOperationName(), {result},
                 TypeRange{input.getType()},
                 {at.getNamedAttr("low", literal(0, node, symbol))})
            ->getResult(0);
  fixedValues.insert(result);
  return result;
}

LogicalResult Importer::chargeSourceWalk(const AstNode &node,
                                         SourceWalkSummary &summary,
                                         bool expressionNode) {
  TableQueryCharge charge;
  std::string reason;
  bool fits = TableQueryBudget::add(charge, TableQueryResource::Work, 1);
  if (node.kind() == "Constant") {
    auto raw = dyn_cast_or_null<DictionaryAttr>(node.get("value"));
    auto spelling = raw ? raw.getAs<StringAttr>("integer") : StringAttr();
    if (spelling)
      fits &= TableQueryBudget::add(charge, TableQueryResource::ConstantBytes,
                                    spelling.getValue().size());
  }
  if (!fits || !queryBudget.reserve(charge, reason))
    return mlir::emitError(node.location(b.getContext(), source.path))
           << (fits ? reason : "scalar helper source budget exhausted");
  if (expressionNode && !pureCheckedAdd(summary.nodes, 1))
    return failure();
  summary.depth =
      std::max(summary.depth, queryBudget.used(TableQueryResource::Nesting));
  return success();
}

FailureOr<Value> Importer::expression(
    const AstNode &node, OpBuilder &at, FlatSymbolRefAttr ownerSymbol,
    llvm::StringMap<Value> &values, llvm::StringMap<Instance *> &instances,
    std::optional<Type> expected,
    llvm::StringMap<SmallVector<Value>> *captures) {
  if (!captures && activeRule && activeRule->outputs)
    captures = activeRule->outputs;
  // Inside a structured ordered body, a Call nested in an expression is a
  // call of that body and resolves through its resolver: one result is the
  // value, none or several is an error, and an ordinary Call falls through.
  if (structuredSource && node.kind() == "Call" && activeSourceEffects &&
      structuredCallResolver) {
    auto invocation = structuredCallResolver(node, at, values);
    if (failed(invocation))
      return failure();
    if (invocation->has_value()) {
      if (invocation->value().size() != 1)
        return mlir::emitError(node.location(b.getContext(), source.path))
               << "a call nested in an expression requires one result";
      return invocation->value().front();
    }
  }
  // Structured source reads a Rule of the enclosing Module as its result of
  // this cycle, one sac.result per read. Rule bodies and helpers keep the
  // ordinary visibility checks.
  if (structuredSource && node.kind() == "Name" && activeBehavioralDecl &&
      !activeSourceEffects && !activeValueHelper && !activeHelperFrame) {
    StringRef name = node.string("id");
    auto *binding = nestedRuleBinding(name);
    auto &moduleRules = sourceRules[activeBehavioralDecl->node.string("name")];
    auto rule = moduleRules.find(name);
    // The Rule's declared results are known before its body is lowered.
    if (binding && rule != moduleRules.end()) {
      if (rule->second.results.size() != 1)
        return mlir::emitError(node.location(b.getContext(), source.path))
               << "a Rule read as a value requires exactly one result: '"
               << name << "'";
      Value result =
          createOp(at, node.location(b.getContext(), source.path),
                   "sac.result", {}, {rule->second.results.front()},
                   {at.getNamedAttr("rule",
                                    FlatSymbolRefAttr::get(b.getContext(), name)),
                    at.getNamedAttr("ordinal", b.getI64IntegerAttr(0))})
              ->getResult(0);
      const Port &output = rule->second.resultContracts.front();
      remember(result, output.sourceKind);
      if (output.fixedBits)
        fixedValues.insert(result);
      return result;
    }
  }
  if (node.kind() == "Name" &&
      failed(requireNestedRuleDataVisible(node.string("id"), node))) return failure();
  if (node.kind() == "Attribute" || node.kind() == "Subscript")
    if (failed(requireNestedRuleDataVisible(assignmentRoot(node), node))) return failure();
  using ac::detail::ValueKind;
  using ac::detail::ValueOpcode;
  auto error = [&] {
    return mlir::emitError(node.location(b.getContext(), source.path));
  };
  auto sourceLiteral = sourceConstant(node);
  auto literalNode = [&](const AstNode &candidate) {
    return candidate.kind() == "Constant" || bool(sourceConstant(candidate));
  };
  auto staticOnly = [&](auto &&self, const AstNode &candidate) -> bool {
    if (auto value = sourceConstant(candidate))
      return isa<ac::MathIntAttr>(value.get("value"));
    if (candidate.kind() == "Constant")
      return static_cast<bool>(
          dyn_cast_or_null<DictionaryAttr>(candidate.get("value")));
    if (candidate.kind() == "Name") {
      // A helper's names are its fixed formals. A coincidentally equal caller
      // parameter spelling must not become a static capture from that module.
      if (activeValueHelper)
        return false;
      for (const ModuleDecl &module : modules)
        if (module.symbol == ownerSymbol)
          return llvm::any_of(module.parameters,
                              [&](const Parameter &parameter) {
                                return parameter.name == candidate.string("id");
                              });
      return false;
    }
    return candidate.kind() == "BinOp" && self(self, candidate.child("left")) &&
           self(self, candidate.child("right"));
  };
  auto makeWidth = [&](unsigned width) {
    return cast<ac::BitsType>(internalBits(width, node, ownerSymbol));
  };
  auto track = [&](Value value, std::optional<ValueKind> kind,
                   std::optional<IntegerInterval> interval =
                       std::nullopt) -> Value {
    remember(value, kind, std::move(interval));
    return value;
  };
  auto needsMath = [&](Value value) {
    auto info = valueInfo(value);
    return arithmeticValues.contains(value) ||
           (info.interval && info.interval->lower.isNegative());
  };
  auto literalWidth = [&](Type type) {
    auto bits = dyn_cast<ac::BitsType>(type);
    return bits && bits.getLiteralWidth();
  };
  auto provenStatic =
      [&](const AstNode &candidate) -> std::optional<llvm::APSInt> {
    // Any still-visible enclosing induction binder retains its ordinal
    // authority across staging captures. Name and SSA origin must both match:
    // copying or rebinding the binder does not grant static-count permission.
    if (candidate.kind() == "Name") {
      auto found = values.find(candidate.string("id"));
      auto origin = [&](Value value) {
        Value captured = originalCaptures.lookup(value);
        return captured ? captured : value;
      };
      for (auto *loop = activeLoop; loop; loop = loop->parent) {
        if (candidate.string("id") != loop->statement.child("target").string("id"))
          continue;
        if (found != values.end() && origin(found->second) == origin(loop->induction)) {
          auto integer = dyn_cast_or_null<ac::MathIntAttr>(
              valueInfo(found->second).closedSourceConstant);
          if (integer)
            return llvm::APSInt(integer.getCanonicalValue());
        }
        break;
      }
    }
    if (!staticOnly(staticOnly, candidate))
      return std::nullopt;
    auto expression = staticExpr(candidate, ownerSymbol);
    if (failed(expression))
      return std::nullopt;
    ac::HardwareAnalysis analysis(*body);
    if (!analysis.isStaticEvaluable(*expression, {}))
      return std::nullopt;
    auto value = analysis.evaluateStatic(*expression, {},
                                         at.getInsertionBlock()->getParentOp());
    if (failed(value))
      return std::nullopt;
    auto integer = dyn_cast<ac::MathIntAttr>(*value);
    return integer ? std::optional<llvm::APSInt>(
                         llvm::APSInt(integer.getCanonicalValue()))
                   : std::nullopt;
  };
  auto provenMask = [&](Value value) {
    auto info = valueInfo(value);
    auto constant = value.getDefiningOp<ac::BitsConstantOp>();
    if (!constant || info.sourceKind != ValueKind::Integer || !info.interval ||
        info.interval->lower.isNegative())
      return false;
    ac::HardwareAnalysis analysis(*body);
    if (!analysis.isStaticEvaluable(constant.getValue(), {}))
      return false;
    auto result = analysis.evaluateStatic(constant.getValue(), {}, constant);
    auto integer = succeeded(result) ? dyn_cast<ac::MathIntAttr>(*result)
                                     : ac::MathIntAttr();
    return integer && !llvm::APSInt(integer.getCanonicalValue()).isNegative();
  };
  auto binary = [&](StringRef opcode, Value left, Value right) -> Value {
    return createOp(at, node.location(b.getContext(), source.path),
                    ac::BitsBinaryOp::getOperationName(), {left, right},
                    TypeRange{left.getType()},
                    {at.getNamedAttr("opcode", at.getStringAttr(opcode))})
        ->getResult(0);
  };
  if (queueCall(node))
    return error() << "queue allocation requires a direct module-body "
                      "three-name Tuple assignment";
  if (moduleCall(node))
    return directModuleCall(node, at, ownerSymbol, values, instances);
#include "PythonImportExpressions.inc"
  if (staticOnly(staticOnly, node) &&
      (!expected || isa<ac::BitsType>(*expected))) {
    ac::HardwareAnalysis analysis(*body);
    std::optional<llvm::APSInt> known;
    ac::StaticExprAttr expression;
    if (structuredSource && sourceLiteral) {
      if (auto integer = sourceLiteral.getAs<ac::MathIntAttr>("value"))
        known = llvm::APSInt(integer.getCanonicalValue());
    } else if (structuredSource && node.kind() == "Constant") {
      if (auto encoded = dyn_cast_or_null<DictionaryAttr>(node.get("value"));
          encoded && encoded.getAs<StringAttr>("integer")) {
        auto integer = parseStaticInteger(
            b, encoded.getAs<StringAttr>("integer").getValue(), error);
        if (failed(integer))
          return failure();
        known = llvm::APSInt(integer->getCanonicalValue());
      }
    }
    if (!known) {
      auto lowered = staticExpr(node, ownerSymbol);
      if (failed(lowered))
        return failure();
      expression = *lowered;
      if (analysis.isStaticEvaluable(expression, {})) {
        auto evaluated = analysis.evaluateStatic(
            expression, {}, at.getInsertionBlock()->getParentOp());
        if (failed(evaluated))
          return failure();
        if (auto integer = dyn_cast<ac::MathIntAttr>(*evaluated))
          known = llvm::APSInt(integer.getCanonicalValue());
      }
    }
    Type type;
    if (expected && !known)
      type = *expected;
    if (expected && known && !known->isNegative()) {
      auto hint = cast<ac::BitsType>(*expected);
      auto width = hint.getLiteralWidth();
      if (!width && !analysis.isStaticEvaluable(hint.getWidth(), {})) {
        // An unresolved parameter remains contextual; its default is not a
        // proof for all bindings. Mathematical consumers require later proof.
        type = *expected;
      } else {
        if (!width) {
          auto resolved = analysis.evaluateStatic(
              hint.getWidth(), {}, at.getInsertionBlock()->getParentOp());
          if (failed(resolved))
            return failure();
          width = dyn_cast<ac::MathIntAttr>(*resolved);
        }
        if (!width)
          return error() << "integer literal hint requires an integer width";
        llvm::APSInt amount(width.getCanonicalValue());
        if (amount.isNegative() || amount.isZero() ||
            amount.getActiveBits() > std::numeric_limits<unsigned>::digits)
          return error()
                 << "integer literal hint requires a legal finite width";
        if (known->getActiveBits() <= amount.getZExtValue())
          type = *expected;
      }
    }
    if (!type && known) {
      uint64_t width = known->isNegative()
                           ? known->getSignificantBits()
                           : std::max(1u, known->getActiveBits());
      if (width > std::numeric_limits<unsigned>::max())
        return error()
               << "literal width exceeds compiler representation capacity";
      type = makeWidth(static_cast<unsigned>(width));
    } else if (!type)
      return error()
             << "static integer width is unproved without concrete bindings";
    Attribute payload = expression;
    if (known && known->isNegative()) {
      auto width = llvm::APSInt(cast<ac::BitsType>(type)
                                    .getLiteralWidth()
                                    .getCanonicalValue())
                       .getZExtValue();
      auto encoded =
          llvm::APSInt(known->sextOrTrunc(static_cast<unsigned>(width)), true);
      payload = bitsConstantLiteral(
          ac::MathIntAttr::get(at.getContext(), encoded), node, ownerSymbol);
    } else if (structuredSource && known) {
      payload = ac::MathIntAttr::get(at.getContext(), *known);
    }
    Value value =
        createOp(at, node.location(b.getContext(), source.path),
                 ac::BitsConstantOp::getOperationName(), {}, TypeRange{type},
                 {at.getNamedAttr("value", payload)})
            ->getResult(0);
    std::optional<IntegerInterval> interval;
    if (known) {
      auto upper = ac::detail::evaluateValue(
          ValueOpcode::Add,
          {ac::MathIntAttr::get(at.getContext(), *known),
           ac::MathIntAttr::get(at.getContext(), llvm::APSInt::getUnsigned(1))},
          error);
      if (failed(upper))
        return failure();
      interval = IntegerInterval{
          *known,
          llvm::APSInt(cast<ac::MathIntAttr>(*upper).getCanonicalValue())};
    }
    if (!known) {
      recordValueInfo({value, ValueKind::Integer, std::nullopt});
      return value;
    }
    remember(value, ValueKind::Integer, interval,
             ac::MathIntAttr::get(at.getContext(), *known));
    return value;
  }
  if (node.kind() == "Name" && !sourceLiteral) {
    if (node.string("id") == "pyc_clk" || node.string("id") == "pyc_rst")
      for (auto &decl : modules)
        if (decl.symbol == ownerSymbol && decl.needsDomain)
          return error() << "generated physical domain pin '"
                         << node.string("id") << "' is not a source value";
    auto found = values.find(node.string("id"));
    if (found == values.end() && activeBehavioralDecl &&
        activeBehavioralDecl->symbol == ownerSymbol &&
        isa<ac::ModuleOp>(at.getInsertionBlock()->getParentOp()) &&
        forwardCallBindings.contains(node.string("id")))
      return forwardModuleValue(node.string("id"), ownerSymbol);
    if (found == values.end())
      return error() << "unknown hardware value '" << node.string("id") << "'";
    return found->second;
  }
  if (node.kind() == "Attribute" && !sourceLiteral && node.child("value").kind() == "Name") {
    StringRef name = node.child("value").string("id");
    auto found = instances.find(name);
    if (found == instances.end())
      return error() << "unknown instance output";
    for (size_t i = 0; i < found->second->outputs.size(); ++i)
      if (found->second->outputs[i].name == node.string("attr"))
        return captures ? (*captures)[name][i]
                        : found->second->op->getResult(i);
    return error() << "unknown instance output '" << node.string("attr") << "'";
  }
  if (node.kind() == "Constant" || sourceLiteral) {
    Attribute literalValue = sourceLiteral ? sourceLiteral.get("value") : node.get("value");
    if (isa<BoolAttr>(literalValue))
      expected = makeWidth(1);
    if (!expected || !isa<ac::BitsType>(*expected))
      return error() << "hardware literal width is ambiguous";
    Attribute payload;
    if (auto boolean = dyn_cast_or_null<BoolAttr>(literalValue)) {
      payload = bitsConstantLiteral(boolean.getValue(), node, ownerSymbol);
    } else {
      auto expression = staticExpr(node, ownerSymbol);
      if (failed(expression))
        return failure();
      payload = *expression;
    }
    Value value =
        createOp(at, node.location(b.getContext(), source.path),
                 ac::BitsConstantOp::getOperationName(), {},
                 TypeRange{*expected}, {at.getNamedAttr("value", payload)})
            ->getResult(0);
    remember(value, ValueKind::Boolean, {}, literalValue);
    return value;
  }
  if (node.kind() == "BinOp") {
    StringRef form = node.child("op").kind();
    if (form == "FloorDiv" || form == "Mod") {
      auto input = expression(node.child("left"), at, ownerSymbol, values,
                              instances, {}, captures);
      if (failed(input))
        return failure();
      if (!fixedValues.contains(*input))
        return error() << "source operator requires supported exact integer or "
                          "width-preserving bitwise lowering";
      auto divisor = provenStatic(node.child("right"));
      ac::HardwareAnalysis analysis(*body);
      if (!divisor) {
        auto rhs = expression(node.child("right"), at, ownerSymbol, values,
                              instances, {}, captures);
        if (failed(rhs))
          return failure();
        if (!fixedValues.contains(*rhs) ||
            !isa<ac::BitsType>(input->getType()) ||
            !isa<ac::BitsType>(rhs->getType()))
          return error() << "runtime unsigned division/remainder requires "
                            "authoritative fixed Bits operands";
        Operation *site = at.getBlock()->getParentOp();
        auto inputWidth = analysis.getPackedWidth(input->getType(), {}, site);
        auto rhsWidth = analysis.getPackedWidth(rhs->getType(), {}, site);
        if (failed(inputWidth) || failed(rhsWidth))
          return failure();
        if (!*inputWidth || *inputWidth != *rhsWidth)
          return error() << "runtime unsigned division/remainder requires "
                            "the same positive operand width";
        auto equivalent =
            equivalentBoundaryTypes(rhs->getType(), input->getType(), site);
        if (failed(equivalent))
          return failure();
        if (!*equivalent)
          return error() << "runtime unsigned division/remainder operand "
                            "hardware types differ";
        Value rhsValue = *rhs;
        if (!ac::areEquivalentHardwareTypes(rhsValue.getType(),
                                            input->getType()))
          rhsValue = boundaryBitsIdentity(rhsValue, input->getType(),
                                          node.child("right"), at, ownerSymbol);
        Value result =
            createOp(at, node.location(b.getContext(), source.path),
                     ac::BitsBinaryOp::getOperationName(), {*input, rhsValue},
                     TypeRange{input->getType()},
                     {at.getNamedAttr(
                         "opcode", at.getStringAttr(
                                       form == "FloorDiv" ? "udiv" : "urem"))})
                ->getResult(0);
        fixedValues.insert(result);
        return result;
      }
      auto result = lowerFixedUnsignedDivRem(
          at, analysis, numericSite(node, ownerSymbol), valueInfo(*input),
          fixedValues.contains(*input), *divisor,
          form == "FloorDiv" ? FixedUnsignedDivRemResult::Quotient
                             : FixedUnsignedDivRemResult::Remainder);
      if (failed(result))
        return failure();
      fixedValues.insert(*result);
      if (form == "Mod")
        remember(*result, std::nullopt,
                 IntegerInterval{llvm::APSInt::getUnsigned(0), *divisor});
      return *result;
    }
    if (form == "RShift" || form == "LShift") {
      FailureOr<Value> input = failure();
      if (form == "LShift") {
        input = expression(node.child("left"), at, ownerSymbol, values,
                           instances, {}, captures);
        if (failed(input))
          return failure();
        if (!fixedValues.contains(*input))
          return error()
                 << "source operator requires supported exact integer or "
                    "width-preserving bitwise lowering";
      }
      auto count = provenStatic(node.child("right"));
      if (!count) {
        auto staticCountError = [&]() -> FailureOr<Value> {
          return error()
                 << (form == "RShift"
                         ? "integer right shift requires a proven static Integer "
                           "count"
                         : "unsigned shift requires a proven static Integer "
                           "count");
        };
        if (form == "RShift")
          input = expression(node.child("left"), at, ownerSymbol, values,
                             instances, {}, captures);
        if (failed(input))
          return failure();
        AstNode countSite = node.child("right");
        auto amount = expression(countSite, at, ownerSymbol, values,
                                 instances, {}, captures);
        if (failed(amount))
          return staticCountError();
        bool liveOrdinal = isLiveStructuredOrdinal(*amount, countSite);
        std::optional<IntegerInterval> shiftedInteger;
        if (!fixedValues.contains(*input)) {
          auto info = valueInfo(*input);
          if (form != "RShift" || !liveOrdinal ||
              info.sourceKind != ValueKind::Integer || !info.interval ||
              info.interval->lower.isNegative())
            return staticCountError();
          // A logical right shift is exact for nonnegative Integers. Keep the
          // original range as an upper bound across all ordinals.
          shiftedInteger = IntegerInterval{llvm::APSInt::getUnsigned(0),
                                            info.interval->upper};
          input = unsignedBoundary(*input, input->getType(), node.child("left"),
                                   at, ownerSymbol);
          if (failed(input))
            return failure();
        }
        if (!fixedValues.contains(*amount)) {
          // The compact loop represents the live binder as a bounded ordinal.
          // An alias or a rebinding has no authority as the induction binder.
          if (!liveOrdinal)
            return staticCountError();
          amount = unsignedBoundary(*amount, amount->getType(), countSite, at,
                                    ownerSymbol);
          if (failed(amount))
            return failure();
        }
        auto result = fixedUnsignedShift(
            *input, *amount, form == "LShift" ? "shl" : "lshr", node,
            node.child("left"), countSite, at, ownerSymbol);
        if (succeeded(result) && shiftedInteger) {
          fixedValues.erase(*result);
          remember(*result, ValueKind::Integer, shiftedInteger);
          arithmeticValues.insert(*result);
        }
        return result;
      }
      if (count->isNegative())
        return error() << (form == "RShift"
                               ? "integer right-shift count must be nonnegative"
                               : "unsigned shift count must be nonnegative");
      if (form == "RShift")
        input = expression(node.child("left"), at, ownerSymbol, values,
                           instances, {}, captures);
      if (failed(input))
        return failure();
      if (fixedValues.contains(*input))
        return fixedUnsignedShift(*input, *count,
                                  form == "LShift" ? "shl" : "lshr", node, at,
                                  ownerSymbol);
      auto result = lowerExactIntegerShiftRight(
          at, numericSite(node, ownerSymbol), valueInfo(*input), *count);
      if (failed(result))
        return failure();
      recordValueInfo(*result);
      arithmeticValues.insert(result->value);
      // The count has its own existing static proof; do not give aliases new
      // admission in the count position.
      if (auto closed = valueInfo(*input).closedSourceConstant) {
        auto evaluated = ac::detail::evaluateValue(
            ValueOpcode::Shr,
            {closed, ac::MathIntAttr::get(at.getContext(), *count)}, error);
        if (failed(evaluated))
          return failure();
        if (failed(recordClosed(result->value, *evaluated, node)))
          return failure();
      }
      return result->value;
    }
    std::optional<ValueOpcode> arithmetic;
    if (form == "Add")
      arithmetic = ValueOpcode::Add;
    if (form == "Sub")
      arithmetic = ValueOpcode::Sub;
    if (form == "Mult")
      arithmetic = ValueOpcode::Mul;
    if (arithmetic) {
      for (const AstNode &operand : {node.child("left"), node.child("right")})
        if ((operand.kind() == "Constant" && isa<BoolAttr>(operand.get("value"))) ||
            (sourceConstant(operand) && isa<BoolAttr>(sourceConstant(operand).get("value"))))
          return error()
                 << "mathematical arithmetic requires Integer operands; "
                    "Boolean literal cannot be implicitly converted";
      if (literalNode(node.child("left")) &&
          !literalNode(node.child("right"))) {
        auto right = expression(node.child("right"), at, ownerSymbol, values,
                                instances, {}, captures);
        if (failed(right))
          return failure();
        if (fixedValues.contains(*right)) {
          auto left = expression(node.child("left"), at, ownerSymbol, values,
                                 instances, right->getType(), captures);
          if (failed(left) || !ac::areEquivalentHardwareTypes(left->getType(),
                                                              right->getType()))
            return error() << "unsigned arithmetic operand width mismatch";
          auto result = binary(form == "Add"   ? "add"
                               : form == "Sub" ? "sub"
                                               : "mul",
                               *left, *right);
          fixedValues.insert(result);
          return result;
        }
      }
      auto lhs = expression(node.child("left"), at, ownerSymbol, values,
                            instances, {}, captures);
      if (succeeded(lhs) && fixedValues.contains(*lhs) &&
          isa<ac::BitsType>(lhs->getType())) {
        auto rhs = expression(node.child("right"), at, ownerSymbol, values,
                              instances, lhs->getType(), captures);
        if (failed(rhs))
          return failure();
        if (!ac::areEquivalentHardwareTypes(lhs->getType(), rhs->getType()))
          return error() << "unsigned arithmetic operands require equal widths";
        if (!fixedValues.contains(*rhs) &&
            !literalNode(node.child("right")))
          return error() << "unsigned arithmetic requires explicitly typed "
                            "bits operands";
        auto result = binary(form == "Add"   ? "add"
                             : form == "Sub" ? "sub"
                                             : "mul",
                             *lhs, *rhs);
        fixedValues.insert(result);
        return result;
      }
      auto rhs = expression(node.child("right"), at, ownerSymbol, values,
                            instances, {}, captures);
      if (failed(lhs) || failed(rhs))
        return failure();
      if (isa<ac::EnumType>(lhs->getType()) ||
          isa<ac::EnumType>(rhs->getType()))
        return error() << "Enum arithmetic requires explicit enum_to_bits";
      auto result = lowerExactIntegerBinary(at, numericSite(node, ownerSymbol),
                                            *arithmetic, valueInfo(*lhs),
                                            valueInfo(*rhs));
      if (failed(result))
        return failure();
      recordValueInfo(*result);
      arithmeticValues.insert(result->value);
      if (failed(
              propagateClosed(result->value, *arithmetic, {*lhs, *rhs}, node)))
        return failure();
      return result->value;
    }
    StringRef opcode = form == "BitAnd"   ? "and"
                       : form == "BitOr"  ? "or"
                       : form == "BitXor" ? "xor"
                                          : StringRef();
    if (opcode.empty())
      return error() << "source operator requires supported exact integer or "
                        "width-preserving bitwise lowering";
    FailureOr<Value> lhs = failure(), rhs = failure();
    auto leftMask = form == "BitAnd" ? provenStatic(node.child("left"))
                                     : std::optional<llvm::APSInt>();
    if ((leftMask && !leftMask->isNegative()) ||
        (literalNode(node.child("left")) && !expected)) {
      rhs = expression(node.child("right"), at, ownerSymbol, values, instances,
                       leftMask ? expected : std::optional<Type>(), captures);
      if (failed(rhs))
        return failure();
      lhs =
          expression(node.child("left"), at, ownerSymbol, values, instances,
                     form == "BitAnd" &&
                             valueInfo(*rhs).sourceKind == ValueKind::Integer &&
                             literalWidth(rhs->getType()) && leftMask &&
                             !leftMask->isNegative()
                         ? std::optional<Type>()
                         : std::optional<Type>(rhs->getType()),
                     captures);
    } else {
      lhs = expression(node.child("left"), at, ownerSymbol, values, instances,
                       expected, captures);
      if (failed(lhs))
        return failure();
      std::optional<Type> hint = lhs->getType();
      auto mask = form == "BitAnd" ? provenStatic(node.child("right"))
                                   : std::optional<llvm::APSInt>();
      if (form == "BitAnd" &&
          valueInfo(*lhs).sourceKind == ValueKind::Integer &&
          literalWidth(lhs->getType()) && mask && !mask->isNegative())
        hint.reset();
      rhs = expression(node.child("right"), at, ownerSymbol, values, instances,
                       hint, captures);
    }
    if (failed(lhs) || failed(rhs))
      return failure();
    if (isa<ac::EnumType>(lhs->getType()) || isa<ac::EnumType>(rhs->getType()))
      return error() << "Enum bitwise operations require explicit enum_to_bits";
    if (failed(normalizeFixedIntegerPeer(*lhs, *rhs, node, at, ownerSymbol,
                                         /*requireClosed=*/false)))
      return failure();
    bool mathematical = needsMath(*lhs) || needsMath(*rhs);
    auto leftInfo = valueInfo(*lhs), rightInfo = valueInfo(*rhs);
    if (leftInfo.sourceKind && rightInfo.sourceKind &&
        leftInfo.sourceKind != rightInfo.sourceKind)
      return error() << "bitwise operands have different known Boolean and "
                        "Integer kinds";
    bool constantMask = provenMask(*lhs) || provenMask(*rhs);
    bool representations =
        literalWidth(lhs->getType()) && literalWidth(rhs->getType());
    if (form == "BitAnd" && leftInfo.sourceKind == ValueKind::Integer &&
        rightInfo.sourceKind == ValueKind::Integer &&
        (mathematical || (constantMask && representations &&
                          leftInfo.interval && rightInfo.interval))) {
      auto result =
          lowerExactIntegerBinary(at, numericSite(node, ownerSymbol),
                                  ValueOpcode::AndBits, leftInfo, rightInfo);
      if (failed(result))
        return failure();
      recordValueInfo(*result);
      if (mathematical)
        arithmeticValues.insert(result->value);
      if (failed(propagateClosed(result->value, ValueOpcode::AndBits,
                                 {*lhs, *rhs}, node)))
        return failure();
      return result->value;
    }
    if (mathematical)
      return error() << "mathematical bitwise composition requires a proven "
                        "constant mask";
    if (!ac::areEquivalentHardwareTypes(rhs->getType(), lhs->getType()))
      return error() << "binary operands require equal bits types";
    auto kind = leftInfo.sourceKind == rightInfo.sourceKind
                    ? leftInfo.sourceKind
                    : std::nullopt;
    auto result = track(binary(opcode, *lhs, *rhs), kind);
    bool mixedOneBit =
        ac::areEquivalentHardwareTypes(lhs->getType(), makeWidth(1)) &&
        (fixedValues.contains(*lhs) ||
         leftInfo.sourceKind == ValueKind::Boolean) &&
        (fixedValues.contains(*rhs) ||
         rightInfo.sourceKind == ValueKind::Boolean) &&
        (fixedValues.contains(*lhs) || fixedValues.contains(*rhs));
    if (mixedOneBit ||
        (fixedValues.contains(*lhs) && fixedValues.contains(*rhs))) {
      fixedValues.insert(result);
      forgetValueInfo(result);
    }
    bool boolean = valueInfo(result).sourceKind == ValueKind::Boolean;
    auto sourceOpcode =
        form == "BitAnd"
            ? (boolean ? ValueOpcode::AndBool : ValueOpcode::AndBits)
        : form == "BitOr"
            ? (boolean ? ValueOpcode::OrBool : ValueOpcode::OrBits)
            : (boolean ? ValueOpcode::Ne : ValueOpcode::XorBits);
    if (failed(propagateClosed(result, sourceOpcode, {*lhs, *rhs}, node)))
      return failure();
    return result;
  }
  if (node.kind() == "Compare") {
    if (node.array("ops").size() != 1 || node.array("comparators").size() != 1)
      return error() << "hardware comparisons do not support chaining";
    StringRef form = node.item("ops", 0).kind();
    StringRef predicate = form == "Eq"      ? "eq"
                          : form == "NotEq" ? "ne"
                          : form == "Lt"    ? "ult"
                          : form == "LtE"   ? "ule"
                          : form == "Gt"    ? "ugt"
                          : form == "GtE"   ? "uge"
                                            : StringRef();
    if (predicate.empty())
      return error() << "unsupported hardware comparison predicate";
    AstNode left = node.child("left"), right = node.item("comparators", 0);
    FailureOr<Value> lhs = failure(), rhs = failure();
    if (literalNode(left)) {
      rhs = expression(right, at, ownerSymbol, values, instances, {}, captures);
      if (failed(rhs))
        return failure();
      lhs = expression(left, at, ownerSymbol, values, instances, rhs->getType(),
                       captures);
    } else {
      lhs = expression(left, at, ownerSymbol, values, instances, {}, captures);
      if (failed(lhs))
        return failure();
      rhs = expression(right, at, ownerSymbol, values, instances,
                       lhs->getType(), captures);
    }
    if (failed(lhs) || failed(rhs))
      return failure();
    return compareSourceValues(*lhs, *rhs, predicate, left, right, node, at,
                               ownerSymbol);
  }
  if (node.kind() == "IfExp") {
    // Conditional expressions remain pure, including the test and both
    // alternatives even when the test is a source constant.
    bool pureExpression =
        activeSourceEffects && activeSourceEffects->pureExpression;
    if (activeSourceEffects)
      activeSourceEffects->pureExpression = true;
    auto restore = llvm::scope_exit([&] {
      if (activeSourceEffects)
        activeSourceEffects->pureExpression = pureExpression;
    });
    auto cond = expression(node.child("test"), at, ownerSymbol, values,
                           instances, {}, captures);
    if (failed(cond))
      return failure();
    auto condition = predicateView(*cond, node, ownerSymbol);
    if (failed(condition))
      return failure();
    auto yes = expression(node.child("body"), at, ownerSymbol, values,
                          instances, expected, captures);
    if (failed(yes))
      return failure();
    // Scalar branches get the same outer context. Aggregate contextual zero
    // keeps its established peer-type hint without creating scalar authority.
    auto noExpected = isa<ac::BitsType>(yes->getType())
                          ? expected
                          : std::optional<Type>(yes->getType());
    auto no = expression(node.child("orelse"), at, ownerSymbol, values,
                         instances, noExpected, captures);
    if (failed(no))
      return failure();
    auto a = sourceChoice(*yes, node.child("body"));
    auto c = sourceChoice(*no, node.child("orelse"));
    if (failed(a) || failed(c))
      return failure();
    return joinSourceValues(*condition, *a, *c, node, at, ownerSymbol);
  }
  return error() << "unsupported hardware expression '" << node.kind() << "'";
}

FailureOr<Value> Importer::pureTest(
    const AstNode &node, OpBuilder &at, FlatSymbolRefAttr ownerSymbol,
    llvm::StringMap<Value> &values, llvm::StringMap<Instance *> &instances) {
  bool saved = activeSourceEffects && activeSourceEffects->pureExpression;
  if (activeSourceEffects)
    activeSourceEffects->pureExpression = true;
  auto restore = llvm::scope_exit([&] {
    if (activeSourceEffects)
      activeSourceEffects->pureExpression = saved;
  });
  return expression(node, at, ownerSymbol, values, instances);
}

FailureOr<Value>
Importer::compareSourceValues(Value lhs, Value rhs, StringRef predicate,
                              const AstNode &leftSite, const AstNode &rightSite,
                              const AstNode &site, OpBuilder &at,
                              FlatSymbolRefAttr ownerSymbol) {
  using ac::detail::ValueKind;
  using ac::detail::ValueOpcode;
  auto diagnostic = [&] {
    return mlir::emitError(site.location(b.getContext(), source.path));
  };
  Value left = lhs, right = rhs;
  bool nominal =
      isa<ac::EnumType>(lhs.getType()) || isa<ac::EnumType>(rhs.getType());
  if (nominal) {
    if ((predicate != "eq" && predicate != "ne") ||
        !ac::areEquivalentHardwareTypes(lhs.getType(), rhs.getType()))
      return diagnostic()
             << "Enum comparison requires eq/ne and the same nominal type";
    auto a = enumToBits(lhs, leftSite, at, ownerSymbol);
    auto c = enumToBits(rhs, rightSite, at, ownerSymbol);
    if (failed(a) || failed(c))
      return failure();
    left = *a;
    right = *c;
  } else {
    const bool requireClosed =
        !isLiveStructuredOrdinal(lhs, leftSite) &&
        !isLiveStructuredOrdinal(rhs, rightSite);
    if (failed(normalizeFixedIntegerPeer(left, right, site, at, ownerSymbol,
                                         requireClosed)))
      return failure();
    auto a = valueInfo(left), c = valueInfo(right);
    if (a.sourceKind && c.sourceKind && a.sourceKind != c.sourceKind)
      return diagnostic() << "comparison operands have different known Boolean "
                             "and Integer kinds";
    if (arithmeticValues.contains(left) || arithmeticValues.contains(right) ||
        (a.interval && a.interval->lower.isNegative()) ||
        (c.interval && c.interval->lower.isNegative()))
      return diagnostic()
             << "comparison of mathematical intermediates requires full-width "
                "signed type unification";
    if (!isa<ac::BitsType>(left.getType()) ||
        !ac::areEquivalentHardwareTypes(right.getType(), left.getType()))
      return diagnostic() << "comparison operands require equal bits types";
  }
  auto result =
      createOp(at, site.location(b.getContext(), source.path),
               ac::BitsCompareOp::getOperationName(), {left, right},
               TypeRange{internalBits(1, site, ownerSymbol)},
               {at.getNamedAttr("predicate", at.getStringAttr(predicate))})
          ->getResult(0);
  remember(result, ValueKind::Boolean);
  if (!nominal) {
    auto opcode = predicate == "eq"    ? ValueOpcode::Eq
                  : predicate == "ne"  ? ValueOpcode::Ne
                  : predicate == "ult" ? ValueOpcode::Lt
                  : predicate == "ule" ? ValueOpcode::Le
                  : predicate == "ugt" ? ValueOpcode::Gt
                                       : ValueOpcode::Ge;
    if (failed(propagateClosed(result, opcode, {lhs, rhs}, site)))
      return failure();
  }
  return result;
}
FailureOr<Type> Importer::expressionType(const AstNode &node,
                                         llvm::StringMap<Value> &values,
                                         llvm::StringMap<Instance *> &instances,
                                         FlatSymbolRefAttr ownerSymbol,
                                         DictionaryAttr *projectedField) {
  if (projectedField)
    *projectedField = {};
  if ((node.kind() == "Name" || node.kind() == "Attribute" || node.kind() == "Subscript") &&
      failed(requireNestedRuleDataVisible(assignmentRoot(node), node))) return failure();

  AstNode memoryMember = node.kind() == "Call" ? node.child("func") : node;
  if (memoryMember.kind() == "Attribute" &&
      memoryMember.child("value").kind() == "Name") {
    auto found = instances.find(memoryMember.child("value").string("id"));
    if (found != instances.end() && memoryInstance(found->second)) {
      StringRef member = memoryMember.string("attr");
      if (node.kind() == "Call" && (member == "result" || member == "read"))
        return found->second->outputs.front().type;
      return error() << "Memory handle exposes operations, not raw payload fields";
    }
  }

  auto queued = queueExpressionType(node, ownerSymbol, values, instances);
  if (failed(queued)) return failure();
  if (*queued) return **queued;

  auto literalWidth = [&](unsigned width) -> Type {
    return internalBits(width, node, ownerSymbol);
  };
  auto member = resolveEnumMember(node);
  if (failed(member))
    return failure();
  if (*member)
    return Type((*member)->type);
  if (auto producer = fixedResultCall(node); !producer.empty())
    return mlir::emitError(node.location(b.getContext(), source.path))
           << producer
           << " produces fixed results; unpack first into ordinary "
              "local Names";
  if (auto name = fixedCountCall(node); !name.empty()) {
    if (failed(validateFixedCountCall(node, name)))
      return failure();
    auto operand =
        expressionType(node.item("args", 0), values, instances, ownerSymbol);
    if (failed(operand))
      return failure();
    auto shape = resolveFixedCountShape(node, *operand, ownerSymbol, name);
    if (failed(shape))
      return failure();
    return shape->resultType;
  }
  if (node.kind() == "Call" && intrinsic(node.child("func"), "four_state")) {
    auto pattern = fourStatePattern(node);
    if (failed(pattern))
      return failure();
    return Type(internalBits(pattern->size(), node, ownerSymbol));
  }
  if (node.kind() == "Call" && (intrinsic(node.child("func"), "case_eq") ||
                                intrinsic(node.child("func"), "is_known")))
    return Type(internalBits(1, node, ownerSymbol));
  if (concatCall(node)) {
    if (failed(validateConcatCall(node)))
      return failure();
    SmallVector<Type> operands;
    for (size_t i = 0; i < node.array("args").size(); ++i) {
      auto type =
          expressionType(node.item("args", i), values, instances, ownerSymbol);
      if (failed(type))
        return failure();
      operands.push_back(*type);
    }
    return resolveConcatType(node, operands, ownerSymbol);
  }
  if (node.kind() == "Call" && intrinsic(node.child("func"), "enum_to_bits")) {
    if (node.array("args").size() != 1 || !node.array("keywords").empty())
      return error()
             << "enum_to_bits requires exactly one positional Enum value";
    auto input =
        expressionType(node.item("args", 0), values, instances, ownerSymbol);
    if (failed(input))
      return failure();
    auto enumeration = dyn_cast<ac::EnumType>(*input);
    if (!enumeration)
      return error() << "enum_to_bits requires a nominal Enum value";
    auto definition = ac::HardwareAnalysis(*body).resolveEnum(
        enumeration, body->getOperation());
    if (failed(definition))
      return failure();
    return bits(definition->width, node, ownerSymbol);
  }
  if (node.kind() == "Call") {
    TableQueryCharge fee;
    std::string reason;
    bool fits = TableQueryBudget::addProduct(fee, TableQueryResource::Slots,
                    node.path.size() + 1, 3 * ((sizeof(AstStep) + 7) / 8)) &&
                TableQueryBudget::addProduct(fee, TableQueryResource::Work,
                    node.path.size() + 1, 2) &&
                TableQueryBudget::add(fee, TableQueryResource::ConstantBytes, 4);
    for (const AstStep &step : node.path)
      fits &= TableQueryBudget::add(fee, TableQueryResource::Work, step.field.size()) &&
              TableQueryBudget::add(fee, TableQueryResource::ConstantBytes, step.field.size());
    if (!fits || !queryBudget.reserve(fee, reason))
      return error() << "pure helper result type query: "
                     << (fits ? reason : "function path cost exhausted");
    auto helper = resolveValueHelper(node.child("func"), ownerSymbol, &values);
    if (failed(helper)) return failure();
    if (*helper) {
      if ((*helper)->results.size() != 1 || !(*helper)->results.front().type)
        return error() << "pure helper expression requires one declared result";
      // Declaration typing supplies only the physical type here. The actual
      // call still checks its body, arguments and binding boundaries once.
      return (*helper)->results.front().type;
    }
  }
  if (node.kind() == "Assert" || node.kind() == "Expr")
    return literalWidth(1);
  if (auto literal = sourceConstant(node)) {
    if (isa<BoolAttr>(literal.get("value"))) return literalWidth(1);
    auto value = literal.getAs<ac::MathIntAttr>("value");
    if (!value)
      return error() << "source constant width requires an Integer or Boolean literal";
    llvm::APSInt integer(value.getCanonicalValue());
    return literalWidth(integer.isNegative() ? integer.getSignificantBits()
                                             : std::max(1u, integer.getActiveBits()));
  }
  if (node.kind() == "Name") {
    if (structuredSource && activeSourceEffects && activeSourceEffects->states) {
      auto state = activeSourceEffects->states->find(node.string("id"));
      if (state != activeSourceEffects->states->end())
        return state->second.type;
    }
    auto found = values.find(node.string("id"));
    if (found == values.end() && activeBehavioralDecl &&
        activeBehavioralDecl->symbol == ownerSymbol &&
        forwardCallBindings.contains(node.string("id"))) {
      auto value = forwardModuleValue(node.string("id"), ownerSymbol);
      if (failed(value))
        return failure();
      return value->getType();
    }
    if (found == values.end())
      return error() << "unknown hardware value '" << node.string("id") << "'";
    return found->second.getType();
  }
  if (node.kind() == "Attribute") {
    if (node.child("value").kind() == "Name" &&
        !queryBound(node.child("value").string("id"))) {
      auto found = instances.find(node.child("value").string("id"));
      Value binding = values.lookup(node.child("value").string("id"));
      if (found != instances.end() &&
          (!binding || isa<ac::ModuleRefType>(binding.getType()))) {
        for (const Port &port : found->second->outputs)
          if (port.name == node.string("attr"))
            return port.type;
        return error() << "unknown instance output '" << node.string("attr")
                       << "'";
      }
    }
    auto base =
        expressionType(node.child("value"), values, instances, ownerSymbol);
    if (failed(base))
      return failure();
    auto field = accessField(*base, node.string("attr"));
    if (failed(field)) return failure();
    if (projectedField) *projectedField = *field;
    return field->getAs<TypeAttr>("type").getValue();
  }
  if (node.kind() == "Compare")
    return literalWidth(1);
  if (node.kind() == "Constant") {
    if (isa<BoolAttr>(node.get("value")))
      return literalWidth(1);
    auto encoded = dyn_cast_or_null<DictionaryAttr>(node.get("value"));
    auto spelling =
        encoded ? encoded.getAs<StringAttr>("integer") : StringAttr();
    if (!spelling)
      return error() << "observation literal must be bool or integer";
    auto value = parseStaticInteger(b, spelling.getValue(), error);
    if (failed(value))
      return failure();
    llvm::APSInt integer(value->getCanonicalValue());
    if (integer.isNegative())
      return error() << "observation integer literal must be nonnegative";
    return literalWidth(std::max(1u, integer.getActiveBits()));
  }
  if (node.kind() == "BinOp") {
    auto lhs =
        expressionType(node.child("left"), values, instances, ownerSymbol);
    if (succeeded(lhs))
      return lhs;
    return expressionType(node.child("right"), values, instances, ownerSymbol);
  }
  if (node.kind() == "Subscript") {
    auto base =
        expressionType(node.child("value"), values, instances, ownerSymbol);
    if (failed(base))
      return failure();
    if (node.child("slice").kind() == "Slice") {
      auto shape = resolveSlice(node.child("slice"), *base, ownerSymbol);
      if (failed(shape))
        return failure();
      return shape->type;
    }
    if (isa<ac::BitsType>(*base))
      return internalBits(1, node, ownerSymbol);
    auto table = dyn_cast<ac::TableType>(*base);
    if (!table)
      return error() << "subscript requires fixed bits or a table";
    return table.getElementType();
  }
  if (node.kind() == "IfExp")
    return expressionType(node.child("body"), values, instances, ownerSymbol);
  return error() << "cannot infer finite hardware expression type";
}

FailureOr<Value> Importer::trueValue(const AstNode &node, OpBuilder &at,
                                     FlatSymbolRefAttr ownerSymbol) {
  Type type = internalBits(1, node, ownerSymbol);
  return createOp(at, node.location(b.getContext(), source.path),
                  ac::BitsConstantOp::getOperationName(), {}, TypeRange{type},
                  {at.getNamedAttr("value",
                                   bitsConstantLiteral(1, node, ownerSymbol))})
      ->getResult(0);
}

size_t Importer::countSourceAssertions(const AstNode &parent, StringRef field) {
  size_t count = 0;
  for (size_t i = 0; i < parent.array(field).size(); ++i) {
    AstNode statement = parent.item(field, i);
    if (statement.kind() == "Assert")
      ++count;
    else if (statement.kind() == "If")
      count += countSourceAssertions(statement, "body") +
               countSourceAssertions(statement, "orelse");
    else if (statement.kind() == "Match")
      for (size_t arm = 0; arm < statement.array("cases").size(); ++arm)
        count += countSourceAssertions(statement.item("cases", arm), "body");
  }
  return count;
}

bool Importer::observationValueItems(const AstNode &call,
                                     StringRef observationKind,
                                     SmallVectorImpl<AstNode> &items) {
  if (call.kind() != "Call" || !call.array("keywords").empty())
    return false;
  size_t first = observationKind == "log" ? 2 : 1;
  if (observationKind == "report" && call.array("args").size() != 2)
    return false;
  for (size_t i = first; i < call.array("args").size(); ++i) {
    AstNode item = call.item("args", i);
    auto text = item.kind() == "Constant"
                    ? dyn_cast_or_null<StringAttr>(item.get("value"))
                    : StringAttr();
    if (!text)
      items.push_back(item);
  }
  return true;
}

size_t Importer::countSourceChecks(const AstNode &parent, StringRef field) {
  // Source assertions are admitted at any depth; a source observation is only
  // admitted as an unconditional rule statement, so only the rule body's own
  // top level contributes observation groups.
  size_t count = countSourceAssertions(parent, field);
  for (size_t i = 0; i < parent.array(field).size(); ++i) {
    AstNode statement = parent.item(field, i);
    if (statement.kind() != "Expr")
      continue;
    AstNode call = statement.child("value");
    StringRef observationKind;
    if (call.kind() == "Call" && intrinsic(call.child("func"), "log"))
      observationKind = "log";
    else if (call.kind() == "Call" && intrinsic(call.child("func"), "report"))
      observationKind = "report";
    if (observationKind.empty())
      continue;
    SmallVector<AstNode, 4> items;
    if (!observationValueItems(call, observationKind, items))
      continue;
    count += std::max<size_t>(1, items.size());
  }
  return count;
}

FailureOr<Value> Importer::checkAnd(Value lhs, Value rhs, const AstNode &node,
                                    OpBuilder &at, FlatSymbolRefAttr symbol) {
  Value result = createOp(at, node.location(b.getContext(), source.path),
                          ac::BitsBinaryOp::getOperationName(), {lhs, rhs},
                          TypeRange{internalBits(1, node, symbol)},
                          {at.getNamedAttr("opcode", at.getStringAttr("and"))})
                     ->getResult(0);
  remember(result, ac::detail::ValueKind::Boolean);
  return result;
}

FailureOr<Value> Importer::checkNot(Value value, const AstNode &node,
                                    OpBuilder &at, FlatSymbolRefAttr symbol) {
  Value result = createOp(at, node.location(b.getContext(), source.path),
                          ac::BitsUnaryOp::getOperationName(), {value},
                          TypeRange{internalBits(1, node, symbol)},
                          {at.getNamedAttr("opcode", at.getStringAttr("not"))})
                     ->getResult(0);
  remember(result, ac::detail::ValueKind::Boolean);
  return result;
}

LogicalResult Importer::enterCheckBranch(BranchEnvironment &environment,
                                         Value demand, const AstNode &node,
                                         OpBuilder &at,
                                         FlatSymbolRefAttr symbol) {
  if (!environment.continuation)
    return success();
  auto path =
      checkAnd(environment.ambient, environment.continuation, node, at, symbol);
  if (failed(path))
    return failure();
  path = checkAnd(*path, demand, node, at, symbol);
  auto one = constant(internalBits(1, node, symbol), 1, node, at, symbol);
  if (failed(path) || failed(one))
    return failure();
  environment.ambient = *path;
  environment.continuation = *one;
  return success();
}

LogicalResult Importer::captureSourceCheck(const AstNode &statement,
                                           OpBuilder &at,
                                           FlatSymbolRefAttr symbol,
                                           BranchEnvironment &environment) {
  llvm::StringMap<Instance *> noInstances;
  auto &instances =
      activeRule->instances ? *activeRule->instances : noInstances;
  auto condition = expression(statement.child("test"), at, symbol,
                              environment.values, instances);
  if (failed(condition) ||
      failed(predicateView(*condition, statement.child("test"), symbol)))
    return failure();
  auto message = sourceAssertMessage(statement);
  if (failed(message))
    return failure();
  auto path = checkAnd(environment.ambient, environment.continuation, statement,
                       at, symbol);
  auto continued =
      checkAnd(environment.continuation, *condition, statement, at, symbol);
  if (failed(path) || failed(continued))
    return failure();
  activeRule->checks.push_back({statement, *condition, *path, *message});
  environment.continuation = *continued;
  return success();
}

FailureOr<StringAttr>
Importer::sourceAssertMessage(const AstNode &statement) {
  AstNode node = statement.child("msg");
  if (!node)
    return StringAttr();
  auto message = node.kind() == "Constant"
                     ? dyn_cast_or_null<StringAttr>(node.get("value"))
                     : StringAttr();
  if (!message) {
    mlir::emitError(node.location(b.getContext(), source.path))
        << "assert message must be a static string";
    return failure();
  }
  return message;
}

FailureOr<Value> Importer::lowerObservationValue(
    const AstNode &node, OpBuilder &at, FlatSymbolRefAttr symbol,
    llvm::StringMap<Value> &values, llvm::StringMap<Instance *> &instances,
    llvm::StringMap<SmallVector<Value>> *captures) {
  // SAC lowers a state handle to its payload at the reached read. Querying
  // its type in the surface bindings would inspect the handle instead.
  if (structuredSource)
    return expression(node, at, symbol, values, instances, {}, captures);
  // The prequery preserves contextual literal typing and the existing
  // observation admission boundary. The actual lowering remains authoritative
  // for the published SSA type, and the expression is evaluated only once.
  auto expected = expressionType(node, values, instances, symbol);
  if (failed(expected))
    return failure();
  return expression(node, at, symbol, values, instances, *expected, captures);
}

LogicalResult Importer::captureRuleObservation(const AstNode &rule,
                                               const AstNode &statement,
                                               OpBuilder &at,
                                               FlatSymbolRefAttr symbol,
                                               BranchEnvironment &environment) {
  SmallVector<AstNode, 4> valueItems;
  DictionaryAttr spec;
  StringRef intrinsic;
  if (failed(buildObservation(statement, valueItems, spec, intrinsic)))
    return failure();
  llvm::StringMap<Instance *> noInstances;
  auto &instances =
      activeRule->instances ? *activeRule->instances : noInstances;
  auto path = trueValue(statement, at, symbol);
  if (failed(path))
    return failure();
  // One group per hardware value operand; a `log` whose items are all literal
  // still needs one placeholder group so the site is published at all.
  unsigned groups = std::max<size_t>(1, valueItems.size());
  auto &checks = activeRule->checks;
  SmallVector<Value> values;
  for (const AstNode &item : valueItems) {
    auto value = lowerObservationValue(item, at, symbol, environment.values,
                                        instances);
    if (failed(value))
      return failure();
    values.push_back(*value);
  }
  for (unsigned index = 0; index < groups; ++index) {
    SourceCheckCapture capture;
    capture.statement = statement;
    capture.path = *path;
    capture.observationKind = b.getStringAttr(intrinsic);
    capture.observationSpec = spec;
    capture.observationRule = rule;
    capture.observationValues = groups;
    capture.observationCarriesValue = index < values.size();
    capture.condition = capture.observationCarriesValue ? values[index] : *path;
    checks.insert(checks.begin() + activeRule->observationEntries++, capture);
  }
  return success();
}

LogicalResult Importer::publishSourceChecks(Operation *rule,
                                            RuleEvaluation &evaluation,
                                            OpBuilder &at,
                                            FlatSymbolRefAttr symbol) {
  if (evaluation.checks.empty())
    return success();
  SmallVector<Attribute> required;
  unsigned first = rule->getNumResults() - 2 * evaluation.checks.size();
  // The rule result suffix is declared with one-bit slots because a source
  // assertion yields Boolean condition/path values, which the declared slot
  // type already accepts. A source observation yields a hardware value of any
  // type, so only its value slot is republished with the resolved type. The
  // structural lowering retypes every result from its yielded value, which
  // makes this a no-op there; the behavioral lowering has no such pass.
  auto retypeValue = [&](unsigned index, const SourceCheckCapture &capture) {
    rule->getResult(first + 2 * index).setType(capture.condition.getType());
  };
  unsigned observationOrdinal = 0;
  for (size_t index = 0; index < evaluation.checks.size();) {
    const SourceCheckCapture &check = evaluation.checks[index];
    if (!check.observationKind) {
      auto identity = at.getDictionaryAttr(
          {at.getNamedAttr("registration", rule->getAttr("occurrence")),
           at.getNamedAttr("check",
                           sourceOccurrence(at, symbol, check.statement)),
           at.getNamedAttr("obligation", at.getI64IntegerAttr(0))});
      auto kind = at.getStringAttr("assert");
      auto location = sourceSpan(at, source.path, check.statement);
      required.push_back(at.getDictionaryAttr(
          {at.getNamedAttr("id", identity), at.getNamedAttr("kind", kind),
           at.getNamedAttr("location", location)}));
      SmallVector<NamedAttribute> attrs{
          at.getNamedAttr("kind", kind), at.getNamedAttr("location", location),
          at.getNamedAttr("ac.check_id", identity)};
      if (check.message)
        attrs.push_back(at.getNamedAttr("ac.message", check.message));
      createOp(at, check.statement.location(b.getContext(), source.path),
               ac::SourceExpectOp::getOperationName(),
               ValueRange{rule->getResult(first + 2 * index),
                          rule->getResult(first + 2 * index + 1)},
               {}, attrs);
      ++index;
      continue;
    }
    // One `ac.observe` per source site: collect the consecutive entries the
    // site contributed, then publish with the shared true path plus every
    // hardware value operand. This is the same op shape the pure-module
    // instrumentation pass emits for the same source statement.
    size_t end = index + 1;
    while (end < evaluation.checks.size() &&
           sameSourceSite(evaluation.checks[end].statement, check.statement))
      ++end;
    SmallVector<Value> operands{rule->getResult(first + 2 * index + 1)};
    for (size_t item = index; item < end; ++item) {
      if (!evaluation.checks[item].observationCarriesValue)
        continue;
      operands.push_back(rule->getResult(first + 2 * item));
      retypeValue(item, evaluation.checks[item]);
    }
    auto identity = at.getDictionaryAttr(
        {at.getNamedAttr("registration",
                         sourceOccurrence(at, symbol, check.observationRule)),
         at.getNamedAttr("site", sourceOccurrence(at, symbol, check.statement)),
         at.getNamedAttr("ordinal", at.getI64IntegerAttr(observationOrdinal++)),
         at.getNamedAttr("invocation", at.getArrayAttr({})),
         at.getNamedAttr("owner",
                         at.getDictionaryAttr({at.getNamedAttr(
                             "instance_path", at.getArrayAttr({}))}))});
    createOp(at, check.statement.location(b.getContext(), source.path),
             ac::SourceObserveOp::getOperationName(), operands, {},
             {at.getNamedAttr("kind", check.observationKind),
              at.getNamedAttr("spec", check.observationSpec),
              at.getNamedAttr("ac.observation_id", identity),
              at.getNamedAttr("ac.location",
                              sourceSpan(at, source.path, check.statement))});
    index = end;
  }
  rule->setAttr("ac.required_checks", at.getArrayAttr(required));
  return success();
}

FailureOr<bool> Importer::moduleInstanceBinding(
    const AstNode &call, OpBuilder &at, FlatSymbolRefAttr owner,
    const llvm::StringMap<Value> &values,
    llvm::StringMap<Instance *> &instances) {
  if (call.kind() != "Call" || call.child("func").kind() != "Name")
    return false;
  auto found = instances.find(call.child("func").string("id"));
  if (found == instances.end()) return false;
  Instance &target = *found->second;
  if (target.valueHandle)
    return error() << "value Module inputs are bound at their constructor";
  if (target.bound)
    return error() << "each structural instance requires one complete binding";
  RuleEvaluation evaluation;
  evaluation.structural = true;
  evaluation.target = &target;
  evaluation.instances = &instances;
  BranchEnvironment environment;
  environment.values = values;
  auto *previous = std::exchange(activeRule, &evaluation);
  auto restore = llvm::scope_exit([&] { activeRule = previous; });
  if (failed(structuralBinding(call, at, owner, environment))) return failure();
  if (evaluation.bindingValues.size() != target.inputs.size())
    return error() << "structural Module binding did not bind every input";
  target.op->setOperands(evaluation.bindingValues);
  target.bound = true;
  return true;
}

LogicalResult Importer::structuralBinding(const AstNode &call, OpBuilder &at,
                                          FlatSymbolRefAttr symbol,
                                          BranchEnvironment &environment) {
  auto &evaluation = *activeRule;
  Instance *resolved = evaluation.target;
  auto function = call.child("func");
  if (function.kind() == "Name") {
    auto found = evaluation.instances->find(function.string("id"));
    if (found != evaluation.instances->end())
      resolved = found->second;
  }
  if (!resolved)
    return error() << "structural binding has no instance target";
  auto &target = *resolved;
  if (!evaluation.structuralTargets.empty()) {
    if (evaluation.nextStructuralTarget >=
            evaluation.structuralTargets.size() ||
        evaluation.structuralTargets[evaluation.nextStructuralTarget] !=
            &target)
      return error() << "structural instance binding order changed during "
                        "lowering";
    ++evaluation.nextStructuralTarget;
  }
  if (!call.array("args").empty())
    return error() << "each instance requires one complete binding rule";
  llvm::StringMap<AstNode> actuals;
  for (size_t i = 0; i < call.array("keywords").size(); ++i) {
    AstNode keyword = call.item("keywords", i);
    auto name = dyn_cast_or_null<StringAttr>(keyword.get("arg"));
    if (!name || actuals.contains(name.getValue()))
      return error() << "duplicate instance input";
    actuals[name.getValue()] = keyword.child("value");
  }
  for (auto [ordinal, input] : llvm::enumerate(target.inputs)) {
    if (target.clockInput == ordinal || target.resetInput == ordinal) {
      StringRef pin = target.clockInput == ordinal ? "pyc_clk" : "pyc_rst";
      auto value = environment.values.find(pin);
      if (value == environment.values.end())
        return error() << "instance binding lacks inferred physical domain";
      evaluation.bindingValues.push_back(value->second);
      continue;
    }
    auto found = actuals.find(input.name);
    if (found == actuals.end())
      return error() << "missing instance input '" << input.name << "'";
    auto value = expression(found->second, at, symbol, environment.values,
                            *evaluation.instances, input.type);
    if (failed(value))
      return failure();
    auto converted = boundary(*value, input, found->second, at, symbol);
    if (failed(converted))
      return failure();
    evaluation.bindingValues.push_back(*converted);
  }
  size_t inferred = unsigned(target.clockInput.has_value()) +
                    unsigned(target.resetInput.has_value());
  if (actuals.size() + inferred != target.inputs.size())
    return error() << "unknown instance input";
  return success();
}

LogicalResult Importer::buildObservation(const AstNode &statement,
                                         SmallVectorImpl<AstNode> &valueItems,
                                         DictionaryAttr &spec,
                                         StringRef &observationKind) {
  AstNode call =
      statement.kind() == "Expr" ? statement.child("value") : AstNode();
  observationKind = {};
  if (call.kind() == "Call" && intrinsic(call.child("func"), "log"))
    observationKind = "log";
  else if (call.kind() == "Call" && intrinsic(call.child("func"), "report"))
    observationKind = "report";
  if (observationKind.empty())
    return error() << "unsupported rule instrumentation statement";
  SmallVector<Attribute> items;
  if (!call.array("keywords").empty())
    return error() << observationKind
                   << " observation does not accept keywords";
  if (observationKind == "log") {
    if (call.array("args").size() < 2)
      return error() << "log requires level, event and optional items";
    auto level =
        dyn_cast_or_null<StringAttr>(call.item("args", 0).get("value"));
    auto event =
        dyn_cast_or_null<StringAttr>(call.item("args", 1).get("value"));
    if (call.item("args", 0).kind() != "Constant" ||
        call.item("args", 1).kind() != "Constant" || !level || !event ||
        !llvm::is_contained(
            ArrayRef<StringRef>{"debug", "info", "warning", "error"},
            level.getValue()) ||
        event.getValue().empty())
      return error() << "log requires a valid static level and event";
    for (size_t i = 2; i < call.array("args").size(); ++i) {
      AstNode item = call.item("args", i);
      auto text = item.kind() == "Constant"
                      ? dyn_cast_or_null<StringAttr>(item.get("value"))
                      : StringAttr();
      if (text) {
        items.push_back(b.getDictionaryAttr(
            {b.getNamedAttr("kind", b.getStringAttr("literal")),
             b.getNamedAttr("text", text)}));
      } else {
        unsigned valueOrdinal = valueItems.size();
        valueItems.push_back(item);
        items.push_back(b.getDictionaryAttr(
            {b.getNamedAttr("kind", b.getStringAttr("value")),
             b.getNamedAttr("ordinal", b.getI32IntegerAttr(valueOrdinal))}));
      }
    }
    spec = b.getDictionaryAttr(
        {b.getNamedAttr("level", level), b.getNamedAttr("event", event),
         b.getNamedAttr("items", b.getArrayAttr(items))});
    return success();
  }
  if (call.array("args").size() != 2)
    return error() << "report requires a static name and one value";
  auto name = dyn_cast_or_null<StringAttr>(call.item("args", 0).get("value"));
  if (call.item("args", 0).kind() != "Constant" || !name ||
      name.getValue().empty())
    return error() << "report name must be a nonempty static string";
  valueItems.push_back(call.item("args", 1));
  spec = b.getDictionaryAttr({b.getNamedAttr("name", name)});
  return success();
}

LogicalResult Importer::emitInstrumentation(
    const ModuleDecl &module, const AstNode &rule, const AstNode &statement,
    unsigned ordinal, OpBuilder &at, llvm::StringMap<Value> &moduleValues,
    llvm::StringMap<Instance *> &instances) {
  SmallVector<AstNode, 4> dynamicValues;
  DictionaryAttr spec;
  StringRef intrinsic;
  if (failed(buildObservation(statement, dynamicValues, spec, intrinsic)))
    return failure();

  SmallVector<Value> captures;
  for (const auto &entry : moduleValues)
    captures.push_back(entry.second);
  for (const auto &entry : instances)
    for (Value output : entry.second->op->getResults())
      captures.push_back(output);

  // Reserve the known result arity while building this private Rule. Payload
  // result types are published from the actual yielded SSA below, never from
  // the contextual observation prequery.
  SmallVector<Type> resultTypes(dynamicValues.size() + 1,
                                internalBits(1, statement, module.symbol));

  std::string name =
      (Twine(rule.string("name")) + "." + "observe." + Twine(ordinal)).str();
  Operation *ruleOp = createOp(
      at, statement.location(b.getContext(), source.path),
      ac::RuleOp::getOperationName(), captures, resultTypes,
      {at.getNamedAttr("name", at.getStringAttr(name)),
       at.getNamedAttr("occurrence",
                       sourceOccurrence(at, module.symbol, statement))},
      1);
  Block *block = new Block();
  ruleOp->getRegion(0).push_back(block);
  llvm::StringMap<Value> values;
  unsigned captureOrdinal = 0;
  for (const auto &entry : moduleValues)
    values[entry.first()] =
        captureValue(block, captures[captureOrdinal++], ruleOp->getLoc());
  llvm::StringMap<SmallVector<Value>> capturedOutputs;
  for (const auto &entry : instances)
    for (const Port &port : entry.second->outputs) {
      (void)port;
      capturedOutputs[entry.first()].push_back(
          captureValue(block, captures[captureOrdinal++], ruleOp->getLoc()));
    }

  OpBuilder inside = OpBuilder::atBlockEnd(block);
  SmallVector<Value> yields;
  {
    auto path = trueValue(statement, inside, module.symbol);
    if (failed(path))
      return failure();
    yields.push_back(*path);
    for (const AstNode &valueNode : dynamicValues) {
      auto value = lowerObservationValue(valueNode, inside, module.symbol,
                                          values, instances, &capturedOutputs);
      if (failed(value))
        return failure();
      yields.push_back(*value);
    }
  }
  // Type discovery supplies admission hints, while ordinary expression
  // lowering owns the resolved payload type (for example, literal + u8).
  // Publish those actual yielded types, as the behavioral check path does.
  for (auto [result, yielded] : llvm::zip(ruleOp->getResults(), yields))
    result.setType(yielded.getType());
  createOp(inside, statement.location(b.getContext(), source.path),
           ac::YieldOp::getOperationName(), yields, {}, {});

  DictionaryAttr identity = b.getDictionaryAttr(
      {b.getNamedAttr("registration", sourceOccurrence(b, module.symbol, rule)),
       b.getNamedAttr("site", sourceOccurrence(b, module.symbol, statement)),
       b.getNamedAttr("ordinal", b.getI64IntegerAttr(ordinal)),
       b.getNamedAttr("invocation", b.getArrayAttr({})),
       b.getNamedAttr("owner", b.getDictionaryAttr({b.getNamedAttr(
                                   "instance_path", b.getArrayAttr({}))}))});
  {
    SmallVector<Value> operands{ruleOp->getResult(0)};
    for (unsigned i = 1; i < ruleOp->getNumResults(); ++i)
      operands.push_back(ruleOp->getResult(i));
    createOp(at, statement.location(b.getContext(), source.path),
             ac::SourceObserveOp::getOperationName(), operands, {},
             {at.getNamedAttr("kind", at.getStringAttr(intrinsic)),
              at.getNamedAttr("spec", spec),
              at.getNamedAttr("ac.observation_id", identity),
              at.getNamedAttr("ac.location",
                              sourceSpan(at, source.path, statement))});
  }
  return success();
}

NestedRuleBinding *Importer::nestedRuleBinding(StringRef name) {
  if (!activeNestedRuleScope) return nullptr;
  auto found = activeNestedRuleScope->bindings.find(b.getStringAttr(name));
  return found == activeNestedRuleScope->bindings.end() ? nullptr : &found->second;
}

FailureOr<SourceDeclarationOrder> Importer::nestedRuleOrder(
    const AstNode &use, const AstNode &declaration) {
  return sourceDeclarationOrder(source, activeNestedRuleScope->owner->node,
      use, declaration, [&](uint64_t work) {
        TableQueryCharge fee;
        std::string reason;
        bool fits = TableQueryBudget::add(fee, TableQueryResource::Work, work);
        if (fits && queryBudget.reserve(fee, reason)) return true;
        mlir::emitError(use.location(b.getContext(), source.path))
            << "ordered-Rule lookup: " << (fits ? reason : "work counter exhausted");
        return false;
      });
}

LogicalResult Importer::requireNestedRuleDataVisible(StringRef name,
                                                      const AstNode &use) {
  if (queryBound(name) || (activeHelperFrame &&
                          activeHelperFrame->localNames.contains(name)))
    return success();
  auto *binding = nestedRuleBinding(name);
  if (!binding) return success();
  if (activeSourceEffects || activeValueHelper || activeHelperFrame)
    return mlir::emitError(use.location(b.getContext(), source.path))
           << "local Rule result is not a Rule input; wire through a child Module interface";
  if (!binding->registered || binding->results.empty())
    return mlir::emitError(use.location(b.getContext(), source.path))
           << "autonomous Rule has no available result: '" << name << "'";
  return success();
}

LogicalResult Importer::requireNestedRuleDataTarget(StringRef name,
                                                     const AstNode &assignment) {
  auto *binding = nestedRuleBinding(name);
  if (!binding) return success();
  return mlir::emitError(assignment.location(b.getContext(), source.path))
         << "autonomous Rule declaration cannot be rebound: '" << name << "'";
}

void Importer::noteNestedRuleDataBinding(StringRef name) {
  if (auto *binding = nestedRuleBinding(name)) binding->phase = NestedRulePhase::Data;
}

LogicalResult Importer::noteNestedRuleDeclaration(const AstNode &declaration) {
  auto *binding = nestedRuleBinding(declaration.string("name"));
  if (!binding) return success();
  if (failed(chargeLoopDescriptorWork(declaration, "ordered-Rule declaration identity",
          1 + binding->declaration.path.size() + declaration.path.size()))) return failure();
  if (!sameSourceSite(binding->declaration, declaration))
    return error() << "nested Rule declaration identity differs";
  binding->phase = NestedRulePhase::Declared;
  return success();
}

FailureOr<const SourceRuleCallPlan *> Importer::checkedRuleRegistration(
    const AstNode &call, const AstNode &selectedDeclaration) {
  if (!activeNestedRuleScope || activeNestedRuleScope->owner->transactionEffects)
    return error() << "Rule registration requires its current nontransaction module";
  auto &module = *activeNestedRuleScope->owner;
  if (failed(chargeLoopDescriptorWork(call, "ordered-Rule registration identity",
          8 + 2 * (module.node.path.size() + call.path.size() + selectedDeclaration.path.size()) +
          module.node.value.size() + call.value.size() + selectedDeclaration.value.size())))
    return failure();
  auto function = dyn_cast_or_null<DictionaryAttr>(call.get("func"));
  auto kind = function ? function.getAs<StringAttr>("kind") : StringAttr();
  auto fields = function ? function.getAs<DictionaryAttr>("fields") : DictionaryAttr();
  auto name = fields ? fields.getAs<StringAttr>("id") : StringAttr();
  if (call.kind() != "Call" || !kind || kind.getValue() != "Name" || !name ||
      call.path.size() != module.node.path.size() + 3 ||
      call.path.back().field != "value" || call.path.back().index)
    return error() << "Rule call must be a complete Module/System registration";
  auto lookup = ruleWrites.lookup(module.node, call, [&](uint64_t work) {
    return succeeded(chargeLoopDescriptorWork(call, "ordered-Rule plan lookup", work));
  });
  if (failed(lookup)) return failure();
  const auto *plan = *lookup;
  if (!plan || !sameSourceSite(plan->module, module.node) ||
      !sameSourceSite(plan->occurrence, call) || !sameSourceSite(plan->rule, selectedDeclaration) ||
      selectedDeclaration.fields().getAs<StringAttr>("name") != name)
    return error() << "Rule registration differs from its exact source write plan";
  auto found = activeNestedRuleScope->bindings.find(name);
  auto *binding = found == activeNestedRuleScope->bindings.end() ? nullptr : &found->second;
  if (binding) {
    auto order = nestedRuleOrder(call, binding->declaration);
    if (failed(order)) return failure();
    if (!sameSourceSite(binding->declaration, selectedDeclaration) ||
        *order == SourceDeclarationOrder::Unrelated ||
        (*order == SourceDeclarationOrder::Before && binding->phase == NestedRulePhase::Data))
      return error() << "ordinary data binding is not a callable Rule";
  }
  return plan;
}

LogicalResult Importer::noteNestedRuleRegistration(const AstNode &call) {
  if (!activeNestedRuleScope || call.kind() != "Call") return success();
  if (failed(chargeLoopDescriptorWork(call, "ordered-Rule registration binding", 6)))
    return failure();
  auto function = dyn_cast_or_null<DictionaryAttr>(call.get("func"));
  auto kind = function ? function.getAs<StringAttr>("kind") : StringAttr();
  auto fields = function ? function.getAs<DictionaryAttr>("fields") : DictionaryAttr();
  auto name = fields ? fields.getAs<StringAttr>("id") : StringAttr();
  if (!kind || kind.getValue() != "Name" || !name) return success();
  auto found = activeNestedRuleScope->bindings.find(name);
  if (found == activeNestedRuleScope->bindings.end()) return success();
  auto *binding = &found->second;
  auto plan = checkedRuleRegistration(call, binding->declaration);
  if (failed(plan)) return failure();
  if (binding->registered) return error() << "Rule declaration must be registered exactly once";
  binding->registered = true;
  return success();
}

LogicalResult Importer::emitModule(ModuleDecl &decl) {
  auto previousOwners = std::move(helperOwnerBindings);
  helperOwnerBindings.clear();
  auto restoreOwners = llvm::scope_exit([&] { helperOwnerBindings = std::move(previousOwners); });
  NestedRuleScope scope;
  scope.owner = &decl;
  auto *previousScope = std::exchange(activeNestedRuleScope, &scope);
  auto restoreScope = llvm::scope_exit([&] { activeNestedRuleScope = previousScope; });
  for (size_t i = 0; i < decl.node.array("body").size(); ++i) {
    TableQueryCharge pathFee;
    std::string pathReason;
    bool pathFits = TableQueryBudget::add(pathFee, TableQueryResource::Work, decl.node.path.size() + 3) &&
        TableQueryBudget::addProduct(pathFee, TableQueryResource::Slots,
            3 * (decl.node.path.size() + 2), (sizeof(AstStep) + 7) / 8);
    if (!pathFits || !queryBudget.reserve(pathFee, pathReason))
      return error() << "ordered-Rule inventory: " << (pathFits ? pathReason : "path storage exhausted");
    auto declaration = decl.node.item("body", i);
    if (declaration.kind() != "FunctionDef" || !hasDecorator(declaration, "rule")) continue;
    StringRef name = declaration.string("name");
    if (names.contains(name) || structs.contains(name) || enums.contains(name) ||
        llvm::any_of(decl.inputs, [&](const Port &port) { return port.name == name; }) ||
        llvm::any_of(decl.parameters, [&](const Parameter &p) { return p.name == name; }))
      return error() << "nested Rule conflicts with a source, input or static binding";
    for (auto [j, raw] : llvm::enumerate(decl.node.array("body"))) {
      if (failed(chargeLoopDescriptorWork(declaration, "ordered-Rule callable inventory", 4 + name.size())))
        return failure();
      auto other = dyn_cast<DictionaryAttr>(raw);
      auto kind = other ? other.getAs<StringAttr>("kind") : StringAttr();
      auto fields = other ? other.getAs<DictionaryAttr>("fields") : DictionaryAttr();
      auto otherName = fields ? fields.getAs<StringAttr>("name") : StringAttr();
      if (j != i && kind && kind.getValue() == "FunctionDef" &&
          otherName && otherName.getValue() == name)
        return error() << "duplicate nested callable binding";
    }
    TableQueryCharge fee;
    std::string reason;
    uint64_t count = scope.bindings.size() + 1;
    using Bucket = llvm::DenseMap<StringAttr, NestedRuleBinding>::value_type;
    uint64_t oldCapacity = scope.bindings.getMemorySize() / sizeof(Bucket);
    uint64_t capacity = std::max(uint64_t(64), oldCapacity);
    while (count * 4 >= capacity * 3) capacity *= 2;
    bool fits = (capacity <= oldCapacity ||
                TableQueryBudget::addProduct(fee, TableQueryResource::Slots,
                    capacity, (sizeof(Bucket) + 7) / 8)) &&
                TableQueryBudget::add(fee, TableQueryResource::Work,
                    (capacity > oldCapacity ? scope.bindings.size() : 0) + declaration.path.size() + 1) &&
                TableQueryBudget::addProduct(fee, TableQueryResource::Slots,
                    declaration.path.size(), (sizeof(AstStep) + 7) / 8);
    if (!fits || !queryBudget.reserve(fee, reason))
      return error() << "ordered-Rule inventory: " << (fits ? reason : "storage counter exhausted");
    scope.bindings.reserve(count);
    auto key = declaration.fields().getAs<StringAttr>("name");
    if (!scope.bindings.try_emplace(key, NestedRuleBinding{
            declaration, NestedRulePhase::Future, false, behavioralRules.contains(name)}).second)
      return error() << "duplicate nested Rule declaration";
  }
  if (structuredSource)
    return emitStructuredModule(decl);
  if (decl.transactionEffects)
    return emitSourceTransactions(decl);
  if (decl.behavioral)
    return emitBehavioral(decl);
  SmallVector<Attribute> params;
  for (const Parameter &p : decl.parameters) {
    ac::StaticExprAttr defaultValue;
    if (p.value) {
      auto value = staticExpr(*p.value, decl.symbol);
      if (failed(value))
        return failure();
      defaultValue = *value;
    }
    params.push_back(ac::getStaticParameterAttr(b, p.name, defaultValue));
  }
  b.setInsertionPointToEnd(body->getBody());
  Operation *module = createOp(
      b, decl.node.location(b.getContext(), source.path),
      ac::ModuleOp::getOperationName(), {}, {},
      {b.getNamedAttr(SymbolTable::getSymbolAttrName(),
                      b.getStringAttr(decl.symbol.getValue())),
       b.getNamedAttr("source_owner", owner),
       b.getNamedAttr("parameters", b.getArrayAttr(params)),
       b.getNamedAttr("function_type", TypeAttr::get(decl.type)),
       b.getNamedAttr("type_parameters", b.getArrayAttr({})),
       b.getNamedAttr("input_names", portNames(b, decl.inputs)),
       b.getNamedAttr("output_names", portNames(b, decl.outputs)),
       b.getNamedAttr("ac.declaration_role", b.getStringAttr("definition")),
       b.getNamedAttr("ac.origin",
                      sourceOccurrence(b, decl.symbol, decl.node))},
      1);
  if (decl.references && !decl.references.empty())
    module->setAttr("ac.reference_parameters", decl.references);
  if (decl.executionModel)
    module->setAttr("ac.execution_model", decl.executionModel);
  if (failed(validateExecutionModelDeclaration(module, decl.executionModel)))
    return failure();
  if (decl.system)
    module->setAttr("ac.root_kind", b.getStringAttr("system"));
  if (decl.systemSamples)
    module->setAttr("ac.system_samples", decl.systemSamples);
  for (NamedAttribute attr : decl.sourceCallAttrs)
    module->setAttr(attr.getName(), attr.getValue());
  if (failed(ac::detail::verifyModuleSourceCallContract(module)))
    return failure();
  Block *graph = new Block();
  module->getRegion(0).push_back(graph);
  llvm::StringMap<Value> values;
  for (const Port &input : decl.inputs) {
    Value argument = graph->addArgument(input.type, module->getLoc());
    values[input.name] = argument;
    remember(argument, input.sourceKind);
    if (input.fixedBits)
      fixedValues.insert(argument);
  }
  OpBuilder at = OpBuilder::atBlockEnd(graph);
  SmallVector<Instance, 0> storage;
  size_t instanceCount = 0;
  llvm::StringSet<> ruleNames, parameterNames, localBindings;
  for (const Parameter &parameter : decl.parameters)
    parameterNames.insert(parameter.name);
  for (size_t i = 0; i < decl.node.array("body").size(); ++i) {
    AstNode statement = decl.node.item("body", i);
    if (statement.kind() == "Assign" &&
        statement.child("value").kind() == "Call")
      ++instanceCount;
    if (statement.kind() == "FunctionDef")
      ruleNames.insert(statement.string("name"));
  }
  storage.reserve(instanceCount);
  llvm::StringMap<Instance *> instances;
  llvm::StringMap<AstNode> rules;
  llvm::StringSet<> tupleForbidden;
  for (const Port &input : decl.inputs)
    tupleForbidden.insert(input.name);
  for (const auto &name : parameterNames)
    tupleForbidden.insert(name.getKey());
  for (const auto &name : ruleNames)
    tupleForbidden.insert(name.getKey());
  SmallVector<AstNode> registrations;
  AstNode returned;

  for (size_t i = 0; i < decl.node.array("body").size(); ++i) {
    AstNode stmt = decl.node.item("body", i);
    if (staticReferenceAssignments.contains(namespaceSite(stmt)))
      continue;
    if (docstring(stmt))
      continue;
    if (stmt.kind() == "FunctionDef") {
      if (stmt.array("decorator_list").empty()) {
        if (failed(declareValueHelper(stmt, decl.symbol, values))) return failure();
        continue;
      }
      if (!hasDecorator(stmt, "rule") || rules.contains(stmt.string("name")))
        return error() << "nested functions require unique @rule names";
      rules[stmt.string("name")] = stmt;
      if (failed(noteNestedRuleDeclaration(stmt))) return failure();
      continue;
    }
    AstNode statementCall = llvm::is_contained(
        ArrayRef<StringRef>{"Assign", "AnnAssign", "Expr", "Return"}, stmt.kind())
        ? stmt.child("value") : AstNode();
    if (statementCall.kind() == "Call" && statementCall.child("func").kind() == "Name" &&
        rules.contains(statementCall.child("func").string("id"))) {
      auto checked = checkedRuleRegistration(statementCall,
          rules[statementCall.child("func").string("id")]);
      if (failed(checked) || failed(noteNestedRuleRegistration(statementCall))) return failure();
    }
    if (stmt.kind() == "Assign") {
      auto declarationError = [&] {
        return mlir::emitError(stmt.location(b.getContext(), source.path));
      };
      auto fixedTargets = fixedResultTargets(stmt);
      if (failed(fixedTargets))
        return failure();
      if (*fixedTargets) {
        if (returned)
          return declarationError()
                 << "pure module local declaration after Return is unsupported";
        auto bound = bindFixedResults(stmt, at, decl.symbol, values, instances,
                                      nullptr, tupleForbidden, true);
        if (failed(bound))
          return failure();
        for (StringRef name : **fixedTargets)
          localBindings.insert(name);
        continue;
      }
      if (stmt.array("targets").size() != 1 ||
          stmt.item("targets", 0).kind() != "Name")
        return declarationError()
               << "module assignment requires one immutable Name target";
      StringRef instanceName = stmt.item("targets", 0).string("id");
      if (localBindings.contains(instanceName))
        return declarationError()
               << "module local cannot be rebound or shadowed: '"
               << instanceName << "'";
      AstNode rhs = stmt.child("value");
      StringRef calleeName =
          rhs.kind() == "Call" && rhs.child("func").kind() == "Name"
              ? rhs.child("func").string("id")
              : StringRef();
      auto binding = names.find(calleeName);
      if (binding != names.end() &&
          binding->second.category == BindingCategory::Enum)
        return declarationError()
               << "Enum declarations do not have source constructors";
      if (binding == names.end() ||
          binding->second.category != BindingCategory::Module) {
        if (returned)
          return declarationError()
                 << "pure module local declaration after Return is unsupported";
        bool intrinsic = llvm::is_contained(
            ArrayRef<StringRef>{"module", "rule", "system", "log", "report",
                                "bool", "int", "range", "Annotated"},
            instanceName);
        if (values.contains(instanceName) || instances.contains(instanceName) ||
            parameterNames.contains(instanceName) ||
            (ruleNames.contains(instanceName) && !nestedRuleBinding(instanceName)) || names.contains(instanceName) ||
            names.contains(instanceName) || intrinsic)
          return declarationError()
                 << "module local shadows an existing binding: '"
                 << instanceName << "'";
        if (failed(requireNestedRuleDataTarget(instanceName, stmt))) return failure();
        auto value = expression(rhs, at, decl.symbol, values, instances);
        if (failed(value))
          return failure();
        // Naming a wire neither changes its SSA identity/facts nor creates a
        // declaration boundary at which to narrow the value.
        values[instanceName] = *value;
        localBindings.insert(instanceName);
        noteNestedRuleDataBinding(instanceName);
        continue;
      }
      if (values.contains(calleeName) || parameterNames.contains(calleeName) ||
          instances.contains(calleeName) || ruleNames.contains(calleeName))
        return declarationError()
               << "module constructor is shadowed by a lexical binding: '"
               << calleeName << "'";
      if (nestedRuleBinding(instanceName))
        return declarationError() << "module instance conflicts with nested Rule";
      if (names.contains(instanceName))
        return declarationError()
               << "module instance shadows a source binding: '" << instanceName
               << "'";
      if (instances.contains(instanceName))
        return error() << "unknown callee or duplicate instance";
      DictionaryAttr calleeAttrs =
          binding->second.declaration
              ? binding->second.declaration->getAttrDictionary()
              : DictionaryAttr();
      bool systemCallee =
          calleeAttrs ? bool(calleeAttrs.getAs<StringAttr>("ac.root_kind"))
                      : modules[local[calleeName]].system;
      if (systemCallee)
        return declarationError()
               << "@system is root-only and cannot be instantiated as a child";
      if (!calleeAttrs) {
        ModuleDecl &target = modules[local[calleeName]];
        if (target.persistent || target.behavioral)
          return error() << "persistent child instantiation is unsupported";
        auto attrs = moduleSignatureAttrs(target);
        if (failed(attrs))
          return failure();
        calleeAttrs = *attrs;
      }
      auto actuals = bindParameters(calleeAttrs, stmt.child("value"), decl.symbol);
      auto typeActuals =
          bindTypeArguments(calleeAttrs, stmt.child("value"), decl.symbol);
      if (failed(actuals) || failed(typeActuals))
        return failure();
      Instance instance;
      instance.name = instanceName.str();
      instance.node = stmt;
      instance.callee = binding->second.symbol;
      instance.declaration = binding->second.declaration;
      instance.parameters = std::move(*actuals);
      instance.typeArguments = std::move(*typeActuals);
      if (auto domain =
              calleeAttrs.getAs<DictionaryAttr>("ac.domain_inputs")) {
        auto clock = domain.getAs<IntegerAttr>("clock");
        auto reset = domain.getAs<IntegerAttr>("reset");
        if (!clock || !reset || clock.getValue().isNegative() ||
            reset.getValue().isNegative() ||
            clock.getValue().getActiveBits() > 32 ||
            reset.getValue().getActiveBits() > 32)
          return error() << "callee has invalid inferred domain metadata";
        instance.clockInput = clock.getValue().getZExtValue();
        instance.resetInput = reset.getValue().getZExtValue();
      }
      auto signature = cast<FunctionType>(
          calleeAttrs.getAs<TypeAttr>("function_type").getValue());
      auto appendPorts = [&](StringRef namesAttribute, TypeRange types,
                             SmallVectorImpl<Port> &ports) -> LogicalResult {
        auto names = calleeAttrs.getAs<ArrayAttr>(namesAttribute);
        if (!names || names.size() != types.size())
          return error() << "callee port names do not match signature";
        for (auto [index, pair] : llvm::enumerate(llvm::zip(names, types))) {
          auto [name, formalType] = pair;
          auto type = substitute(formalType, calleeAttrs, instance.parameters,
                                 instance.typeArguments);
          if (failed(type))
            return failure();
          std::optional<ac::detail::ValueKind> kind;
          bool fixed = false;
          if (!binding->second.declaration) {
            const auto &target = modules[local[calleeName]];
            const auto &declared = namesAttribute == "input_names"
                                       ? target.inputs
                                       : target.outputs;
            kind = declared[index].sourceKind;
            fixed = declared[index].fixedBits;
          } else if (binding->second.builtin &&
                     headers.isTrustedBuiltin(dyn_cast<ac::ModuleImportOp>(
                         binding->second.declaration)) &&
                     (binding->second.remote == "dff" ||
                      binding->second.remote == "dffe")) {
            if (auto formal = dyn_cast<ac::TypeParamType>(formalType)) {
              const auto call = stmt.child("value");
              for (size_t i = 0; i < call.array("keywords").size(); ++i) {
                auto keyword = call.item("keywords", i);
                auto actualName =
                    dyn_cast_or_null<StringAttr>(keyword.get("arg"));
                if (actualName == formal.getName()) {
                  kind = annotationKind(keyword.child("value"));
                  fixed = fixedAnnotation(keyword.child("value"));
                }
              }
            } else {
              // The trusted DFF/DFFE catalog declares only Boolean controls
              // beside its T payload. This is a leaf contract, not width
              // inference.
              kind = ac::detail::ValueKind::Boolean;
            }
          }
          ports.push_back(
              {cast<StringAttr>(name).getValue().str(), *type, stmt, kind, fixed});
        }
        return success();
      };
      if (failed(appendPorts("input_names", signature.getInputs(),
                             instance.inputs)) ||
          failed(appendPorts("output_names", signature.getResults(),
                             instance.outputs)))
        return failure();
      SmallVector<Type> resultTypes;
      for (const Port &p : instance.outputs)
        resultTypes.push_back(p.type);
      instance.op = createOp(
          at, stmt.location(b.getContext(), source.path),
          ac::InstanceOp::getOperationName(), {}, resultTypes,
          {at.getNamedAttr("instance_name", at.getStringAttr(instance.name)),
           at.getNamedAttr("callee", instance.callee),
           at.getNamedAttr("parameters", at.getArrayAttr(instance.parameters)),
           at.getNamedAttr("type_arguments",
                           at.getArrayAttr(instance.typeArguments)),
           at.getNamedAttr("occurrence",
                           sourceOccurrence(at, decl.symbol, stmt))});
      for (auto [output, port] :
           llvm::zip(instance.op->getResults(), instance.outputs)) {
        remember(output, port.sourceKind);
        if (port.fixedBits) fixedValues.insert(output);
      }
      storage.push_back(std::move(instance));
      instances[instanceName] = &storage.back();
      continue;
    }
    if (stmt.kind() == "Expr") {
      AstNode call = stmt.child("value");
      auto bound = moduleInstanceBinding(call, at, decl.symbol, values, instances);
      if (failed(bound)) return failure();
      if (*bound) continue;
      if (call.kind() == "Call") {
        auto helper = resolveValueHelper(call.child("func"), decl.symbol);
        if (failed(helper)) return failure();
        if (*helper) {
          if (failed(valueHelperCall(call, at, decl.symbol, values, instances))) return failure();
          continue;
        }
      }
      if (call.kind() != "Call" || call.child("func").kind() != "Name" ||
          !call.array("args").empty() || !call.array("keywords").empty() ||
          !rules.contains(call.child("func").string("id")))
        return error() << "module expression must register @rule";
      registrations.push_back(call);
      continue;
    }
    if (stmt.kind() == "Return") {
      if (failed(fixedResultTargets(stmt)))
        return failure();
      if (returned)
        return error() << "multiple module returns";
      returned = stmt;
      continue;
    }
    if (stmt.kind() == "Nonlocal")
      return error() << "nonlocal persistent state is forbidden";
    return error() << "unsupported structural module statement '" << stmt.kind()
                   << "'";
  }

  for (const AstNode &registration : registrations) {
    StringRef ruleName = registration.child("func").string("id");
    AstNode rule = rules[ruleName];
    Instance *target = nullptr;
    AstNode call;
    unsigned observationCount = 0;
    // Structural rules publish their observations through the module-level
    // instrumentation pass below, so the rule result suffix reserves slots for
    // source assertions only.
    size_t checkCount = countSourceAssertions(rule, "body");
    for (size_t i = 0; i < rule.array("body").size(); ++i) {
      AstNode stmt = rule.item("body", i);
      if (docstring(stmt))
        continue;
      if (stmt.kind() == "Nonlocal")
        return error() << "nonlocal writes are forbidden";
      if (stmt.kind() == "Return" && !stmt.child("value"))
        continue;
      if (stmt.kind() == "Assert" ||
          (checkCount && (stmt.kind() == "If" || stmt.kind() == "Match")))
        continue;
      if (stmt.kind() != "Expr")
        return error()
               << "pure rules support instance binding, assert, log, and "
                  "report statements";
      AstNode candidate = stmt.child("value");
      if (candidate.kind() == "Call" &&
          (intrinsic(candidate.child("func"), "log") ||
           intrinsic(candidate.child("func"), "report"))) {
        ++observationCount;
        continue;
      }
      if (candidate.kind() == "Call" &&
          candidate.child("func").kind() == "Name") {
        StringRef callee = candidate.child("func").string("id");
        auto found = instances.find(callee);
        if (found != instances.end()) {
          if (target)
            return error() << "one rule binds one instance";
          target = found->second;
          call = candidate;
          continue;
        }
      }
      return error() << "unsupported expression statement in pure rule";
    }
    if (!target && !checkCount && !observationCount)
      return error() << "registered rule has no hardware behavior";
    if (target && target->bound)
      return error() << "each instance requires one complete binding rule";
    // Declared before the binding block because the module-level
    // instrumentation pass below must still see which observation sites the
    // rule-body walker deferred to it.
    RuleEvaluation evaluation;
    if (target || checkCount) {
      SmallVector<Value> captures;
      for (const auto &item : values)
        captures.push_back(item.second);
      for (const Instance &item : storage)
        llvm::append_range(captures, item.op->getResults());
      SmallVector<Type> resultTypes;
      if (target)
        for (const Port &port : target->inputs)
          resultTypes.push_back(port.type);
      for (size_t i = 0; i < 2 * checkCount; ++i)
        resultTypes.push_back(bits(1, rule, decl.symbol));
      Operation *ruleOp = createOp(
          at, rule.location(b.getContext(), source.path),
          ac::RuleOp::getOperationName(), captures, resultTypes,
          {at.getNamedAttr("name", at.getStringAttr(ruleName)),
           at.getNamedAttr("occurrence",
                           sourceOccurrence(at, decl.symbol, registration))},
          1);
      Block *block = new Block();
      ruleOp->getRegion(0).push_back(block);
      BranchEnvironment environment;
      unsigned ordinal = 0;
      auto captureArgument = [&]() {
        return captureValue(block, captures[ordinal++], ruleOp->getLoc());
      };
      for (const auto &item : values)
        environment.values[item.first()] = captureArgument();
      llvm::StringMap<SmallVector<Value>> capturedOutputs;
      for (const Instance &item : storage)
        for (const Port &port : item.outputs) {
          (void)port;
          capturedOutputs[item.name].push_back(captureArgument());
        }
      OpBuilder inRule = OpBuilder::atBlockEnd(block);
      evaluation.structural = true;
      evaluation.instances = &instances;
      evaluation.outputs = &capturedOutputs;
      evaluation.target = target;
      evaluation.binding = call;
      {
        auto previousRule = std::exchange(activeRule, &evaluation);
        auto restoreRule = llvm::scope_exit([&] { activeRule = previousRule; });
        if (checkCount) {
          auto one = constant(bits(1, rule, decl.symbol), 1, rule, inRule,
                              decl.symbol);
          if (failed(one))
            return failure();
          environment.ambient = environment.continuation = *one;
        }
        llvm::StringSet<> noOwners;
        AstNode ruleReturn;
        if (failed(statements(rule, "body", inRule, decl.symbol, environment,
                              noOwners, ruleReturn)))
          return failure();
        SmallVector<Value> yields = evaluation.bindingValues;
        // The declared dependent width may still be a closed expression while
        // the bound value carries the concrete instantiated type. Republish the
        // resolved binding prefix on the rule results so the yield signature
        // matches, leaving the source-check suffix positions and types
        // untouched.
        for (size_t i = 0; i < yields.size(); ++i)
          ruleOp->getResult(i).setType(yields[i].getType());
        for (const auto &check : evaluation.checks) {
          yields.push_back(check.condition);
          yields.push_back(check.path);
        }
        if (evaluation.checks.size() != checkCount)
          return error()
                 << "source assertion capture count differs from rule suffix";
        createOp(inRule, rule.location(b.getContext(), source.path),
                 ac::YieldOp::getOperationName(), yields, {}, {});
      }
      if (failed(publishSourceChecks(ruleOp, evaluation, at, decl.symbol)))
        return failure();
      if (target) {
        target->op->setOperands(
            ruleOp->getResults().take_front(target->inputs.size()));
        target->bound = true;
      }
    }
    unsigned instrumentationOrdinal = 0;
    // Every observation site the rule-body walker deferred must be published
    // here. The walker and this pass are two independent readings of the same
    // rule body; docs/reference/language.md:842 requires source observations to
    // diagnose rather than disappear, so a divergence between the two must be a
    // named error and never a silent drop.
    SmallVector<std::pair<AstNode, AstNode>, 0> deferred =
        std::move(evaluation.deferredObservations);
    for (size_t i = 0; i < rule.array("body").size(); ++i) {
      AstNode statement = rule.item("body", i);
      AstNode value =
          statement.kind() == "Expr" ? statement.child("value") : AstNode();
      if (statement.kind() == "Assert") {
        ++instrumentationOrdinal;
        continue;
      }
      if (value.kind() != "Call" || (!intrinsic(value.child("func"), "log") &&
                                     !intrinsic(value.child("func"), "report")))
        continue;
      if (failed(emitInstrumentation(decl, rule, statement,
                                     instrumentationOrdinal++, at, values,
                                     instances)))
        return failure();
      llvm::erase_if(deferred, [&](const std::pair<AstNode, AstNode> &site) {
        return sameSourceSite(site.second, statement);
      });
    }
    if (!deferred.empty())
      return mlir::emitError(
                 deferred.front().second.location(b.getContext(), source.path))
             << "'log'/'report' observation in a pure rule was not published";
  }
  for (const Instance &item : storage)
    if (!item.bound)
      return error() << "unbound instance '" << item.name << "'";
  if (decl.system) {
    if (returned)
      return error() << "@system cannot return a value";
    createOp(at, module->getLoc(), ac::YieldOp::getOperationName(), {}, {}, {});
    return success();
  }
  if (!returned || returned.child("value").kind() != "Dict")
    return error() << "module requires named output mapping";
  AstNode mapping = returned.child("value");
  if (mapping.array("keys").size() != decl.outputs.size())
    return error() << "module output arity mismatch";
  SmallVector<Value> outputs;
  for (size_t i = 0; i < decl.outputs.size(); ++i) {
    auto key =
        dyn_cast_or_null<StringAttr>(mapping.item("keys", i).get("value"));
    if (!key || key.getValue() != decl.outputs[i].name)
      return error() << "module output key/order mismatch";
    AstNode outputExpression = mapping.item("values", i);
    auto value = expression(outputExpression, at, decl.symbol, values,
                            instances, decl.outputs[i].type);
    if (failed(value))
      return failure();
    auto converted =
        boundary(*value, decl.outputs[i], outputExpression, at, decl.symbol);
    if (failed(converted))
      return failure();
    outputs.push_back(*converted);
  }
  createOp(at, returned.location(b.getContext(), source.path),
           ac::YieldOp::getOperationName(), outputs, {}, {});
  return success();
}

LogicalResult Importer::preflightProposals(const AstNode &module) {
  // Index exact registration/owner occurrences once. A large shared grant DAG
  // must not pay a full proposal scan for every pair.
  llvm::DenseMap<DictionaryAttr,
                 llvm::DenseMap<DictionaryAttr, const OwnerProposal *>>
      endpoints;
  auto site = [&](const AstNode &node) -> DictionaryAttr {
    if (!grantProof->charge(1 + node.path.size()))
      return {};
    return sourceOccurrence(b, activeBehavioralDecl->symbol, node);
  };
  auto witnessFor = [&](const OwnerProposal &proposal,
                        size_t pathIndex) -> const AddressWitness * {
    const AddressWitness *found = nullptr;
    const auto &path = proposal.write->paths[pathIndex];
    for (const auto &witness : proposal.domains) {
      if (!grantProof->charge(1 + witness.assignment.path.size() +
                              witness.occurrence.path.size()))
        return nullptr;
      if (witness.pathIndex != pathIndex)
        continue;
      if (found || witness.ownerIndex != proposal.ownerIndex ||
          witness.formal != proposal.write->formal || !witness.index ||
          !witness.mask || !isa<ac::BitsType>(witness.index.getType()) ||
          witness.mask.getType() != witness.maskType ||
          !sameSourceSite(witness.assignment, path.assignment) ||
          path.selectors.empty() ||
          path.selectors.front().kind != SourceWriteSelector::Kind::Index ||
          !sameSourceSite(witness.occurrence,
                          path.selectors.front().occurrence))
        return nullptr;
      found = &witness;
    }
    return found;
  };
  for (const auto &proposal : ownerProposals) {
    size_t indexedPaths = 0;
    for (auto [pathIndex, path] : llvm::enumerate(proposal.write->paths)) {
      if (!grantProof->charge())
        return error() << grantProof->failureReason();
      if (!path.selectors.empty() &&
          path.selectors.front().kind == SourceWriteSelector::Kind::Index) {
        ++indexedPaths;
        if (!witnessFor(proposal, pathIndex)) {
          if (!grantProof->failureReason().empty())
            return error() << grantProof->failureReason();
          return error()
                 << "missing or invalid exact assignment-time address witness";
        }
      }
    }
    if (proposal.domains.size() != indexedPaths)
      return error()
             << "address witness count differs from retained indexed paths";
    auto call = site(proposal.callPlan->occurrence),
         owner = site(proposal.write->owner);
    if (!call || !owner)
      return error() << grantProof->failureReason();
    if (!grantProof->charge())
      return error() << grantProof->failureReason();
    if (!endpoints[call].try_emplace(owner, &proposal).second)
      return error()
             << "owner-enable proof has duplicate exact proposal endpoints";
  }
  for (auto [index, pair] : llvm::enumerate(ruleWrites.pendingPairs())) {
    if (!grantProof->charge(1 + pair.module.path.size() + module.path.size()))
      return error() << grantProof->failureReason();
    if (!sameSourceSite(pair.module, module))
      continue;
    auto endpoint = [&](const AstNode &call) -> const OwnerProposal * {
      auto callSite = site(call), ownerSite = site(pair.owner);
      if (!callSite || !ownerSite || !grantProof->charge())
        return nullptr;
      auto foundCall = endpoints.find(callSite);
      if (foundCall == endpoints.end())
        return nullptr;
      if (!grantProof->charge())
        return nullptr;
      auto foundOwner = foundCall->second.find(ownerSite);
      return foundOwner == foundCall->second.end() ? nullptr
                                                   : foundOwner->second;
    };
    auto first = endpoint(pair.firstCall), second = endpoint(pair.secondCall);
    if (!first || !second) {
      if (!grantProof->failureReason().empty())
        return error() << grantProof->failureReason();
      return error() << "pending owner-enable proof is missing an exact "
                        "proposal endpoint";
    }
    auto proof = grantProof->disjoint(first->enable, second->enable);
    if (failed(proof))
      return error() << grantProof->failureReason();
    if (!*proof) {
      // Source Phase A already removed structurally/static-disjoint owner
      // pairs. Recheck its path relation here for each pair, including all
      // later writes.
      if (!grantProof->chargeProduct(first->write->paths.size(),
                                     second->write->paths.size()))
        return error() << grantProof->failureReason();
      for (auto [firstIndex, left] : llvm::enumerate(first->write->paths))
        for (auto [secondIndex, right] :
             llvm::enumerate(second->write->paths)) {
          if (!grantProof->charge(left.selectors.size()) ||
              !grantProof->charge(right.selectors.size()))
            return error() << grantProof->failureReason();
          bool overlap = true;
          for (auto [a, c] : llvm::zip(left.selectors, right.selectors)) {
            if (a.kind != c.kind)
              break;
            if ((a.kind == SourceWriteSelector::Kind::Field &&
                 a.field != c.field) ||
                (a.kind == SourceWriteSelector::Kind::Index &&
                 a.directConstantInteger && c.directConstantInteger &&
                 a.directConstantInteger != c.directConstantInteger)) {
              overlap = false;
              break;
            }
          }
          if (!overlap)
            continue;
          const auto *a = witnessFor(*first, firstIndex);
          const auto *c = witnessFor(*second, secondIndex);
          bool separated = false;
          if (a && c) {
            auto addressProof = grantProof->disjointAtAddress(
                first->enable, second->enable, a->index, c->index);
            if (failed(addressProof))
              return error() << grantProof->failureReason();
            separated = *addressProof;
          } else if (!grantProof->failureReason().empty())
            return error() << grantProof->failureReason();
          if (separated)
            continue;
          auto diagnostic = mlir::emitError(
              right.assignment.location(b.getContext(), source.path));
          diagnostic
              << "overlapping state writes across rule registrations: owner "
                 "enables are not proven mutually exclusive and addresses "
                 "are not proven separated";
          diagnostic.attachNote(
              left.assignment.location(b.getContext(), source.path))
              << "previous overlapping write is here";
          diagnostic.attachNote(
              pair.firstCall.location(b.getContext(), source.path))
              << "previous rule registration is here";
          diagnostic.attachNote(
              pair.secondCall.location(b.getContext(), source.path))
              << "conflicting rule registration is here";
          return failure();
        }
    }
    if (!grantProof->charge())
      return error() << grantProof->failureReason();
    if (!dischargedPairs.insert(index).second)
      return error()
             << "pending owner-enable proof was discharged more than once";
  }
  return success();
}

LogicalResult Importer::preflightQueryCallback(
    const AstNode &callback, const llvm::StringMap<Value> &values,
    SmallVectorImpl<StringRef> &captures, size_t arity, bool mapAggregates,
    SmallVectorImpl<AstNode> *captureSites) {
  auto diagnostic = [&] {
    return mlir::emitError(callback.location(b.getContext(), source.path));
  };
  if (failed(validateTableQueryLambda(callback, diagnostic, arity)))
    return failure();
  auto args = callback.child("args");
  SmallVector<StringRef> parameters;
  for (StringRef field : {"posonlyargs", "args"})
    for (size_t i = 0; i < args.array(field).size(); ++i)
      parameters.push_back(args.item(field, i).string("arg"));
  queryArguments.push_back(parameters);
  auto restore = llvm::scope_exit([&] { queryArguments.pop_back(); });
  llvm::StringSet<> captured;
  auto visit = [&](auto &&self, const AstNode &node,
                   Type context) -> LogicalResult {
    std::string reason;
    if (!queryBudget.enter(reason))
      return diagnostic() << reason;
    auto leave = llvm::scope_exit([&] { queryBudget.leave(); });
    TableQueryCharge charge;
    TableQueryBudget::add(charge, TableQueryResource::Work, 1);
    StringRef name = node.kind() == "Name" ? node.string("id") : StringRef();
    bool sourceOwner = activeSourceEffects && activeSourceEffects->states &&
                       activeSourceEffects->states->contains(name);
    bool capture = !name.empty() && !llvm::is_contained(parameters, name) &&
                   (values.contains(name) || sourceOwner) &&
                   !captured.contains(name);
    if (capture) {
      TableQueryBudget::add(charge, TableQueryResource::Work, 1);
      TableQueryBudget::add(charge, TableQueryResource::Slots, 1);
    }
    if (node.kind() == "Constant") {
      auto encoded = dyn_cast_or_null<DictionaryAttr>(node.get("value"));
      auto spelling =
          encoded ? encoded.getAs<StringAttr>("integer") : StringAttr();
      if (spelling &&
          !TableQueryBudget::add(charge, TableQueryResource::ConstantBytes,
                                 spelling.getValue().size()))
        return diagnostic() << "Table query constant bytes budget exhausted";
    }
    if (!queryBudget.reserve(charge, reason))
      return diagnostic() << reason;
    if (capture) {
      captured.insert(name);
      captures.push_back(name);
      if (captureSites)
        captureSites->push_back(node);
    }
    bool tableLiteral = mapAggregates &&
                        isa_and_nonnull<ac::TableType>(context) &&
                        (node.kind() == "Tuple" || node.kind() == "List");
    if (!tableLiteral &&
        llvm::is_contained(ArrayRef<StringRef>{"NamedExpr", "Lambda", "Await",
                                               "Yield", "YieldFrom", "ListComp",
                                               "SetComp", "DictComp",
                                               "GeneratorExp", "List", "Set",
                                               "Dict", "Tuple", "Starred"},
                           node.kind()))
      return mlir::emitError(node.location(b.getContext(), source.path))
             << "Table query callbacks require closed pure scalar expressions";
    if (node.kind() == "Call") {
      auto function = node.child("func");
      bool pure = false;
      for (StringRef name :
           {"concat", "popcount", "count_leading_zeros", "count_trailing_zeros",
            "enum_to_bits", "four_state", "case_eq", "is_known"})
        pure |= intrinsic(function, name);
      auto binding = lookupBinding(function);
      pure |= binding && binding->category == BindingCategory::Struct &&
              structs.contains(function.string("id"));
      if (!pure)
        return mlir::emitError(node.location(b.getContext(), source.path))
               << "Table query callback call must resolve to a pure scalar "
                  "intrinsic";
    }
    auto childContext = [&](StringRef field, const AstNode &child) -> Type {
      if (!mapAggregates)
        return {};
      if (node.kind() == "keyword" && field == "value")
        return context;
      if (node.kind() == "IfExp" && (field == "body" || field == "orelse"))
        return context;
      if (tableLiteral && field == "elts")
        return cast<ac::TableType>(context).getElementType();
      if (node.kind() == "Call" && field == "keywords") {
        auto function = node.child("func");
        auto binding = lookupBinding(function);
        if (binding && binding->category == BindingCategory::Struct &&
            structs.contains(function.string("id")))
          for (Attribute raw : structFields[function.string("id")]) {
            auto declaration = cast<DictionaryAttr>(raw);
            if (declaration.getAs<StringAttr>("name").getValue() ==
                child.string("arg"))
              return declaration.getAs<TypeAttr>("type").getValue();
          }
      }
      return {};
    };
    for (NamedAttribute field : node.fields()) {
      auto name = field.getName().getValue();
      if (auto child = dyn_cast<DictionaryAttr>(field.getValue())) {
        auto site = node.child(name);
        if (child.getAs<StringAttr>("kind") &&
            failed(self(self, site, childContext(name, site))))
          return failure();
      } else if (auto children = dyn_cast<ArrayAttr>(field.getValue()))
        for (size_t i = 0; i < children.size(); ++i) {
          auto site = node.item(name, i);
          if (auto child = dyn_cast<DictionaryAttr>(children[i]);
              child && child.getAs<StringAttr>("kind") &&
              failed(self(self, site, childContext(name, site))))
            return failure();
        }
    }
    return success();
  };
  return visit(visit, callback.child("body"), Type());
}

FailureOr<Value> Importer::tableValueCall(
    const AstNode &call, OpBuilder &at, FlatSymbolRefAttr symbol,
    llvm::StringMap<Value> &values, llvm::StringMap<Instance *> &instances) {
  auto diagnostic = [&] {
    return mlir::emitError(call.location(b.getContext(), source.path));
  };
  auto function = call.child("func");
  StringRef method = function.string("attr");
  StringRef kind;
  if (method == "map") {
    if (call.array("args").empty() || !call.array("keywords").empty())
      return diagnostic()
             << "Table map requires a positional expression Lambda or typed "
                "pure helper and positional same-shape Tables";
  } else if (method == "fold") {
    if (!call.array("args").empty() || call.array("keywords").size() != 1 ||
        call.item("keywords", 0).string("arg") != "kind")
      return diagnostic()
             << "Table fold requires exactly one literal kind keyword";
    auto value = call.item("keywords", 0).child("value");
    auto spelling = value.kind() == "Constant"
                        ? dyn_cast_or_null<StringAttr>(value.get("value"))
                        : StringAttr();
    if (!spelling ||
        !llvm::is_contained(
            ArrayRef<StringRef>{"add", "mul", "and", "or", "xor", "min", "max"},
            spelling.getValue()))
      return diagnostic()
             << "Table fold kind must be one of add/mul/and/or/xor/min/max";
    kind = spelling.getValue();
  } else if (!call.array("args").empty() || !call.array("keywords").empty())
    return diagnostic() << "Table " << method << " does not accept arguments";
  bool namedCallback = method == "map" &&
                       (call.item("args", 0).kind() == "Name" || call.item("args", 0).kind() == "Attribute");
  std::string reason;
  if (namedCallback) {
    if (!queryArguments.empty())
      return diagnostic()
             << "scalar helpers are unsupported in Table callbacks";
    // Own actual evaluation, typing, staging and temporary cleanup with one
    // shared invocation guard. Callback bodies get no Lambda argument frame.
    if (!queryBudget.enter(reason))
      return diagnostic() << reason;
  }
  auto leaveNamedCallback = llvm::scope_exit([&] {
    if (namedCallback)
      queryBudget.leave();
  });
  TableQueryCharge occurrence;
  bool fits =
      TableQueryBudget::add(occurrence, TableQueryResource::Occurrences, 1) &&
      TableQueryBudget::add(occurrence, TableQueryResource::Slots,
                            method == "map" ? call.array("args").size() : 1);
  if (!fits || !queryBudget.reserve(occurrence, reason))
    return diagnostic() << (fits ? reason
                                 : "Table query binding budget exhausted");
  auto receiver =
      expression(function.child("value"), at, symbol, values, instances);
  if (failed(receiver))
    return failure();
  auto type = dyn_cast<ac::TableType>(receiver->getType());
  ac::HardwareAnalysis analysis(*body);
  auto extent = type ? analysis.getTableShape(type, {}, body->getOperation())
                     : FailureOr<SmallVector<uint64_t>>(failure());
  if (failed(extent) || extent->size() != 1 || !extent->front())
    return diagnostic() << "Table value method requires a positive closed "
                           "one-dimensional Table";
  TableQueryHooks hooks{
      [&](uint64_t value) { return literal(value, call, symbol); },
      [&](uint64_t width) { return bits(width, call, symbol); },
      [&](Value guard, Value yes, Value no, OpBuilder &inside) {
        return select(guard, yes, no, call, inside, symbol);
      },
      [&](Value value, Type type, OpBuilder &inside) {
        return boundaryBitsIdentity(value, type, call, inside, symbol);
      },
      [&](Value original, Value mapped) {
        mapValueFacts(original, mapped);
      },
      [&](Value value) {
        forgetValueFacts(value);
      }};
  TableQueryLowering lowering(at, call.location(b.getContext(), source.path),
                              *body, queryBudget, hooks);
  if (failed(lowering.capture(*receiver)))
    return failure();
  if (method != "map") {
    if (!isa<ac::BitsType>(type.getElementType()))
      return diagnostic() << "Table reduction requires unsigned bits elements";
    if (method != "fold") {
      auto width = analysis.getPackedWidth(type.getElementType(), {},
                                           body->getOperation());
      if (failed(width) || *width != 1)
        return diagnostic()
               << "Table " << method << " requires physical one-bit elements";
    }
    FailureOr<Value> result = failure();
    if (method == "count") {
      // The capture reservation bounds N before N+1 arithmetic or allocation.
      uint64_t bound = extent->front() + 1;
      auto resultType =
          bits(std::max(1u, llvm::Log2_64_Ceil(bound)), call, symbol);
      result = lowering.count(*receiver, resultType);
      if (succeeded(result))
        remember(*result, std::nullopt,
                 IntegerInterval{llvm::APSInt::getUnsigned(0),
                                 llvm::APSInt::getUnsigned(bound)});
    } else
      result = lowering.fold(*receiver, method == "all"   ? "and"
                                        : method == "any" ? "or"
                                                          : kind);
    if (failed(result))
      return failure();
    fixedValues.insert(*result);
    return *result;
  }
  SmallVector<Value> tables{*receiver};
  for (size_t i = 1; i < call.array("args").size(); ++i) {
    auto other =
        expression(call.item("args", i), at, symbol, values, instances);
    if (failed(other))
      return failure();
    auto otherType = dyn_cast<ac::TableType>(other->getType());
    auto otherShape =
        otherType ? analysis.getTableShape(otherType, {}, body->getOperation())
                  : FailureOr<SmallVector<uint64_t>>(failure());
    if (failed(otherShape) || *otherShape != *extent)
      return diagnostic() << "Table map inputs require the same positive "
                             "closed one-dimensional shape";
    if (failed(lowering.capture(*other)))
      return failure();
    tables.push_back(*other);
  }
  auto lambda = call.item("args", 0);
  if (namedCallback)
    return namedHelperMap(call, lambda, tables, lowering, hooks, at, symbol, values);
  SmallVector<StringRef> captures;
  SmallVector<AstNode> captureSites;
  if (failed(preflightQueryCallback(lambda, values, captures, tables.size(),
                                    true, &captureSites)))
    return failure();
  SmallVector<Value> capturedValues;
  for (const AstNode &site : captureSites) {
    auto captured = expression(site, at, symbol, values, instances);
    if (failed(captured))
      return failure();
    capturedValues.push_back(*captured);
  }
  auto args = lambda.child("args");
  SmallVector<StringRef> parameters;
  for (StringRef field : {"posonlyargs", "args"})
    for (size_t i = 0; i < args.array(field).size(); ++i)
      parameters.push_back(args.item(field, i).string("arg"));
  auto loc = lambda.location(b.getContext(), source.path);
  auto temporary =
      createOp(at, loc, ac::RuleOp::getOperationName(), {}, {}, {}, 1);
  auto block = new Block();
  temporary->getRegion(0).push_back(block);
  auto cleanup = llvm::scope_exit([&] {
    for (Value value : block->getArguments())
      hooks.forgetFacts(value);
    for (Operation &operation : *block)
      for (Value value : operation.getResults())
        hooks.forgetFacts(value);
    temporary->erase();
  });
  TableQueryCharge binding;
  fits =
      TableQueryBudget::add(binding, TableQueryResource::Work, tables.size()) &&
      TableQueryBudget::add(binding, TableQueryResource::Slots, tables.size());
  if (!fits || !queryBudget.reserve(binding, reason))
    return diagnostic() << (fits ? reason
                                 : "Table query binding budget exhausted");
  llvm::StringMap<Value> environment;
  for (auto [name, captured] : llvm::zip(captures, capturedValues))
    environment.try_emplace(name, captured);
  SmallVector<Value> rows;
  for (auto [parameter, table] : llvm::zip(parameters, tables)) {
    auto row = block->addArgument(
        cast<ac::TableType>(table.getType()).getElementType(), loc);
    if (isa<ac::BitsType>(row.getType()))
      fixedValues.insert(row);
    rows.push_back(row);
    environment.try_emplace(parameter, row);
  }
  SmallVector<StringRef> queryBindings(parameters);
  llvm::append_range(queryBindings, captures);
  queryArguments.push_back(std::move(queryBindings));
  auto restore = llvm::scope_exit([&] { queryArguments.pop_back(); });
  auto inside = OpBuilder::atBlockEnd(block);
  auto result =
      expression(lambda.child("body"), inside, symbol, environment, instances);
  if (failed(result))
    return failure();
  if (!isa<ac::BitsType, ac::EnumType, ac::StructType>(result->getType()) ||
      (isa<ac::BitsType>(result->getType()) && !fixedValues.contains(*result) &&
       valueInfo(*result).sourceKind != ac::detail::ValueKind::Boolean))
    return diagnostic() << "Table map callback requires a finite Bits, Enum or "
                           "Struct result";
  // Validate the typed uses before staging can hoist a row-independent
  // constructor or splat. A raw Table snapshot is available only through the
  // existing index-proven TableGet route, never as a hidden whole-Table input.
  llvm::DenseSet<Value> rawTables;
  for (Value value : capturedValues) {
    if (isa<ac::TableType>(value.getType()))
      rawTables.insert(value);
  }
  for (Operation &operation : *block)
    for (auto [index, input] : llvm::enumerate(operation.getOperands()))
      if (rawTables.contains(input) &&
          !(isa<ac::TableGetOp>(operation) && index == 0))
        return diagnostic()
               << "Table map raw Table captures require a proven indexed read";
  // Indexed captures also retain their source planes when the index is
  // constant and staging hoists the read instead of constructing a gather.
  llvm::DenseSet<Value> chargedTables(tables.begin(), tables.end());
  for (Value table : rawTables)
    if (chargedTables.insert(table).second && failed(lowering.capture(table)))
      return failure();
  auto staged = lowering.stage(*block, rows, tables, {*result}, true);
  if (failed(staged))
    return failure();
  return staged->front();
}

FailureOr<SmallVector<Value>> Importer::tableQueryResults(
    const AstNode &call, OpBuilder &at, FlatSymbolRefAttr symbol,
    llvm::StringMap<Value> &values, llvm::StringMap<Instance *> &instances) {
  auto diagnostic = [&] {
    return mlir::emitError(call.location(b.getContext(), source.path));
  };
  auto function = call.child("func");
  StringRef method = function.string("attr");
  if (function.kind() != "Attribute" ||
      (method != "first" && method != "argmin") || !call.array("args").empty())
    return diagnostic()
           << "Table query requires keyword-only where/key callbacks";
  AstNode predicate, key;
  for (size_t i = 0; i < call.array("keywords").size(); ++i) {
    auto keyword = call.item("keywords", i);
    if (keyword.string("arg") == "where" && !predicate)
      predicate = keyword.child("value");
    else if (method == "argmin" && keyword.string("arg") == "key" && !key)
      key = keyword.child("value");
    else
      return diagnostic() << "Table query has an invalid or duplicate keyword";
  }
  if (!predicate || (method == "argmin" && !key))
    return diagnostic() << "Table query requires where and argmin requires key";
  auto receiver =
      expression(function.child("value"), at, symbol, values, instances);
  if (failed(receiver))
    return failure();
  auto type = dyn_cast<ac::TableType>(receiver->getType());
  ac::HardwareAnalysis analysis(*body);
  auto extent = type ? analysis.getTableShape(type, {}, body->getOperation())
                     : FailureOr<SmallVector<uint64_t>>(failure());
  if (failed(extent) || extent->size() != 1 || !extent->front())
    return diagnostic()
           << "Table query requires a positive closed one-dimensional Table";
  TableQueryCharge occurrenceCharge;
  TableQueryBudget::add(occurrenceCharge, TableQueryResource::Occurrences, 1);
  std::string reason;
  if (!queryBudget.reserve(occurrenceCharge, reason))
    return diagnostic() << reason;
  TableQueryHooks hooks{
      [&](uint64_t value) { return literal(value, call, symbol); },
      [&](uint64_t width) { return bits(width, call, symbol); },
      [&](Value guard, Value yes, Value no, OpBuilder &inside) {
        return select(guard, yes, no, call, inside, symbol);
      },
      [&](Value value, Type type, OpBuilder &inside) {
        return boundaryBitsIdentity(value, type, call, inside, symbol);
      },
      [&](Value original, Value mapped) {
        mapValueFacts(original, mapped);
      },
      [&](Value value) {
        forgetValueFacts(value);
      }};
  TableQueryLowering lowering(at, call.location(b.getContext(), source.path),
                              *body, queryBudget, hooks);
  SmallVector<StringRef> predicateCaptures, keyCaptures;
  SmallVector<AstNode> predicateCaptureSites, keyCaptureSites;
  if (failed(lowering.capture(*receiver)) ||
      failed(preflightQueryCallback(predicate, values, predicateCaptures, 1,
                                    false, &predicateCaptureSites)) ||
      (key && failed(preflightQueryCallback(key, values, keyCaptures, 1,
                                            false, &keyCaptureSites))))
    return failure();
  llvm::StringMap<Value> capturedValues;
  auto resolveCaptures = [&](ArrayRef<StringRef> names,
                             ArrayRef<AstNode> sites) -> LogicalResult {
    for (auto [name, site] : llvm::zip(names, sites)) {
      if (capturedValues.contains(name))
        continue;
      auto captured = expression(site, at, symbol, values, instances);
      if (failed(captured))
        return failure();
      capturedValues[name] = *captured;
    }
    return success();
  };
  if (failed(resolveCaptures(predicateCaptures, predicateCaptureSites)) ||
      failed(resolveCaptures(keyCaptures, keyCaptureSites)))
    return failure();
  auto callback = [&](const AstNode &lambda, bool isKey,
                      ArrayRef<StringRef> captures) -> FailureOr<Value> {
    auto args = lambda.child("args");
    auto parameter = args.array("args").empty() ? args.item("posonlyargs", 0)
                                                : args.item("args", 0);
    TableQueryCharge binding;
    TableQueryBudget::add(binding, TableQueryResource::Work, 1);
    TableQueryBudget::add(binding, TableQueryResource::Slots, 1);
    if (!queryBudget.reserve(binding, reason))
      return diagnostic() << reason;
    auto loc = lambda.location(b.getContext(), source.path);
    auto temporary =
        createOp(at, loc, ac::TableMapOp::getOperationName(), {*receiver}, {},
                 {at.getNamedAttr("shape", type.getShape()),
                  at.getNamedAttr("operandSegmentSizes",
                                  at.getDenseI32ArrayAttr({1, 0}))},
                 1);
    auto block = new Block();
    temporary->getRegion(0).push_back(block);
    auto row = block->addArgument(type.getElementType(), loc);
    if (isa<ac::BitsType>(row.getType()))
      fixedValues.insert(row);
    auto cleanup = llvm::scope_exit([&] {
      for (Value value : block->getArguments()) {
        forgetValueFacts(value);
      }
      for (Operation &operation : *block)
        for (Value value : operation.getResults()) {
          forgetValueFacts(value);
        }
      temporary->erase();
    });
    llvm::StringMap<Value> environment;
    for (StringRef name : captures)
      environment.try_emplace(name, capturedValues.lookup(name));
    environment.try_emplace(parameter.string("arg"), row);
    SmallVector<StringRef> queryBindings{parameter.string("arg")};
    llvm::append_range(queryBindings, captures);
    queryArguments.push_back(std::move(queryBindings));
    auto restore = llvm::scope_exit([&] { queryArguments.pop_back(); });
    auto inside = OpBuilder::atBlockEnd(block);
    auto result = expression(lambda.child("body"), inside, symbol, environment,
                             instances);
    if (failed(result))
      return failure();
    if (isKey) {
      if (!isa<ac::BitsType>(result->getType()) ||
          !fixedValues.contains(*result))
        return diagnostic()
               << "Table argmin key requires authoritative unsigned fixed bits";
    } else if (failed(predicateView(*result, lambda.child("body"), symbol)))
      return failure();
    auto staged = lowering.stage(*block, row, *receiver, {*result});
    if (failed(staged))
      return failure();
    return staged->front();
  };
  auto predicates = callback(predicate, false, predicateCaptures);
  if (failed(predicates))
    return failure();
  Value keys;
  if (key) {
    auto result = callback(key, true, keyCaptures);
    if (failed(result))
      return failure();
    keys = *result;
  }
  auto results = lowering.choose(*predicates, keys);
  if (failed(results))
    return failure();
  for (Value result : *results)
    fixedValues.insert(result);
  remember(results->front(), std::nullopt,
           IntegerInterval{llvm::APSInt::getUnsigned(0),
                           llvm::APSInt::getUnsigned(extent->front())});
  return results;
}

LogicalResult Importer::prepare() {
  if (failed(scanImports()))
    return failure();
  SmallVector<Attribute> interfaces{owner};
  for (auto dependency : dependencies)
    if (dependency != owner)
      interfaces.push_back(dependency);
  Location loc = source.module.location(b.getContext(), source.path);
  body = unit(b.getContext(), loc, owner, "declarations",
              b.getArrayAttr(interfaces));
  if (structuredSource) {
    // Imported compact declarations already lack inline provenance. Use the
    // same verification contract while staging them and after publication.
    (*body)->setAttr("sac.compact", b.getUnitAttr());
    (*body)->setAttr("sac.unit_kind", b.getStringAttr("implementation"));
  }
  if (failed(scanConstants()) || failed(scanNominals()) ||
      failed(stageImports()) || failed(stageEnums()) || failed(scanStructs()))
    return failure();
  for (auto &item : structs) {
    b.setInsertionPointToEnd(body->getBody());
    createOp(
        b, item.second.location(b.getContext(), source.path),
        ac::StructOp::getOperationName(), {}, {},
        {b.getNamedAttr("sym_name", b.getStringAttr(qualify(item.first()))),
         b.getNamedAttr("fields", structFields[item.first()]),
         b.getNamedAttr("ac.source_owner", owner),
         b.getNamedAttr(
             "ac.origin",
             sourceOccurrence(
                 b,
                 FlatSymbolRefAttr::get(b.getContext(), qualify(item.first())),
                 item.second)),
         b.getNamedAttr("ac.declaration_role", b.getStringAttr("definition"))});
  }
  if (failed(scanModules()) || failed(scanStaticInstanceReferences()) ||
      failed(prepareMemoryBindings()) ||
      failed(inferModuleGraph()))
    return failure();
  (*body)->setAttr(
      "ac.unit_kind",
      b.getStringAttr(modules.empty() ? "declarations" : "implementation"));
  llvm::DenseSet<Attribute> cloned;
  for (Operation &declaration : body->getBody()->getOperations())
    if (auto name = SymbolTable::getSymbolName(&declaration))
      cloned.insert(FlatSymbolRefAttr::get(b.getContext(), name.getValue()));
  if (!structuredSource && llvm::any_of(modules,
                   [](const ModuleDecl &decl) { return decl.persistent; })) {
    // Lowering selects a plain DFF only after proving an unconditional local
    // update; every other leaf retains DFFE. Both canonical primitives are
    // declared here so the choice never invents or copies a primitive later.
    for (StringRef kind : {"dff", "dffe"}) {
      auto builtin = headers.lookupBuiltin(kind);
      if (!builtin || !headers.isTrustedBuiltin(builtin.declaration))
        return error() << "trusted " << kind << " unavailable";
      if (cloned.insert(builtin.symbol).second) {
        auto *copy = builtin.declaration->clone();
        copy->setAttr("ac.declaration_role", b.getStringAttr("import_snapshot"));
        body->getBody()->push_back(copy);
      }
    }
  }
  ac::HardwareAnalysis declarationAnalysis(*body);
  for (auto &item : structs)
    if (failed(declarationAnalysis.getPackedWidth(
            ac::StructType::get(b.getContext(),
                                b.getStringAttr(qualify(item.first()))),
            {}, body->getOperation())))
      return failure();
  if (failed(validateDefaults()))
    return failure();
  SmallVector<ValueHelperDecl *> topHelpers;
  for (auto &entry : valueHelpers)
    if (!entry.second->lexicalOwner) topHelpers.push_back(entry.second.get());
  for (auto *helper : topHelpers)
    if (failed(lowerValueHelper(*helper))) return failure();
  for (const ModuleDecl &decl : modules)
    domainPlans.push_back({decl.node, decl.symbol, decl.type,
                           decl.sourceCallAttrs, decl.needsDomain});
  if (failed(verify(body->getOperation())))
    return failure();
  return success(!diagnosticFailed);
}
FailureOr<StringRef> Importer::fourStatePattern(const AstNode &node) {
  auto argument = node.item("args", 0);
  auto pattern = dyn_cast_or_null<StringAttr>(argument.get("value"));
  if (node.array("args").size() != 1 || !node.array("keywords").empty() ||
      argument.kind() != "Constant" || !pattern || pattern.getValue().empty() ||
      !llvm::all_of(pattern.getValue(), [](char bit) {
        return bit == '0' || bit == '1' || bit == 'x' || bit == 'X' ||
               bit == 'z' || bit == 'Z';
      }))
    return mlir::emitError(node.location(b.getContext(), source.path))
           << "four_state requires one nonempty source string literal "
              "containing only 0/1/x/X/z/Z";
  TableQueryCharge charge;
  std::string reason;
  if (!TableQueryBudget::add(charge, TableQueryResource::ConstantBytes,
                             pattern.getValue().size()) ||
      !TableQueryBudget::add(charge, TableQueryResource::Work,
                             pattern.getValue().size()) ||
      !queryBudget.reserve(charge, reason))
    return error() << "four_state pattern budget exceeded: " << reason;
  return pattern.getValue();
}

FailureOr<OwningOpRef<ModuleOp>> Importer::lower() {
  if (structuredSource) {
    SmallVector<Attribute> imports;
    if (auto interfaces = (*body)->getAttrOfType<ArrayAttr>("ac.interfaces"))
      for (Attribute raw : interfaces)
        if (raw != owner)
          imports.push_back(raw);
    (*body)->setAttr("sac.stage", b.getStringAttr("source"));
    (*body)->setAttr("sac.imports", b.getArrayAttr(imports));
    (*body)->removeAttr("ac.unit_kind");
    (*body)->removeAttr("ac.stage");
    (*body)->removeAttr("ac.interfaces");
  }
  grantProof =
      std::make_unique<OwnerEnableProof>(*body, ruleWrites.spentWork());
  for (ModuleDecl &decl : modules)
    if (failed(emitModule(decl)))
      return failure();
  SmallVector<ValueHelperDecl *> pendingHelpers;
  for (auto &entry : valueHelpers)
    if (entry.second->state == 0) pendingHelpers.push_back(entry.second.get());
  for (auto *helper : pendingHelpers)
    if (failed(lowerValueHelper(*helper))) return failure();
  if (!structuredSource)
    for (auto [index, pair] : llvm::enumerate(ruleWrites.pendingPairs())) {
    if (dischargedPairs.contains(index)) continue;
    // Typed effects transfer these ownership obligations to state/call analysis
    // and independent final transaction verification. Only ordinary Rule pairs
    // are discharged by the legacy combinational owner-enable proof here.
    bool typed = llvm::any_of(modules, [&](const ModuleDecl &decl) {
      return decl.transactionEffects && sameSourceSite(decl.node, pair.module);
    });
    if (!typed) return error() << "pending owner-enable proof ledger is incomplete";
  }
  SmallVector<StringRef> ordered;
  for (const auto &item : names)
    ordered.push_back(item.first());
  llvm::sort(ordered);
  SmallVector<Attribute> exports, imports;
  for (StringRef name : ordered) {
    const Import &item = names[name];
    if (item.category != BindingCategory::Module &&
        item.category != BindingCategory::Struct &&
        item.category != BindingCategory::Enum &&
        item.category != BindingCategory::Helper &&
        item.category != BindingCategory::Constant)
      continue;
    // Structured interfaces can re-export a retained nominal or literal
    // declaration under the local name and record its provider binding.
    if (structuredSource && item.declaration &&
        ((item.provider &&
          !isa<ac::StructOp, ac::EnumOp, ac::ConstantOp>(item.declaration)) ||
         (item.builtin && ac::detail::isExplicitRegisterImport(
                              dyn_cast<ac::ModuleImportOp>(item.declaration)))))
      continue;
    exports.push_back(b.getDictionaryAttr(
        {b.getNamedAttr("name", b.getStringAttr(name)),
         b.getNamedAttr("target", item.symbol),
         b.getNamedAttr("site", namespaceSite(item.site))}));
    if (item.declaration && item.provider && !item.builtin)
      imports.push_back(b.getDictionaryAttr(
          {b.getNamedAttr("source", item.provider),
           b.getNamedAttr("name", b.getStringAttr(item.remote)),
           b.getNamedAttr("target", item.symbol),
           b.getNamedAttr("site", namespaceSite(item.site))}));
  }
  llvm::sort(exports, [](Attribute a, Attribute c) {
    return cast<DictionaryAttr>(a).getAs<StringAttr>("name").getValue() <
           cast<DictionaryAttr>(c).getAs<StringAttr>("name").getValue();
  });
  llvm::sort(imports, [](Attribute a, Attribute c) {
    auto left = cast<DictionaryAttr>(a), right = cast<DictionaryAttr>(c);
    for (StringRef field : {"source", "name"}) {
      int order = ac::detail::compareClosedSourceStructure(left.get(field),
                                                           right.get(field));
      if (order)
        return order < 0;
    }
    auto leftSite = left.getAs<DictionaryAttr>("site");
    auto rightSite = right.getAs<DictionaryAttr>("site");
    int path = ac::detail::compareClosedSourceStructure(
        leftSite.get("ast_path"), rightSite.get("ast_path"));
    if (path)
      return path < 0;
    auto leftLocation = leftSite.getAs<DictionaryAttr>("location");
    auto rightLocation = rightSite.getAs<DictionaryAttr>("location");
    int file = ac::detail::compareClosedSourceStructure(
        leftLocation.get("path"), rightLocation.get("path"));
    if (file)
      return file < 0;
    for (StringRef coordinate : {"line", "column", "end_line", "end_column"}) {
      int order = ac::detail::compareClosedSourceStructure(
          leftLocation.get(coordinate), rightLocation.get(coordinate));
      if (order)
        return order < 0;
    }
    return ac::detail::compareClosedSourceStructure(left.get("target"),
                                                    right.get("target")) < 0;
  });
  if (structuredSource) {
    llvm::DenseMap<std::pair<Attribute, Attribute>, unsigned> importOrdinals;
    for (auto [ordinal, raw] : llvm::enumerate(imports)) {
      auto binding = cast<DictionaryAttr>(raw);
      importOrdinals.try_emplace({binding.get("target"), binding.get("site")},
                                ordinal);
    }
    for (Attribute &raw : exports) {
      auto binding = cast<DictionaryAttr>(raw);
      auto imported =
          importOrdinals.find({binding.get("target"), binding.get("site")});
      if (imported != importOrdinals.end())
        raw = b.getDictionaryAttr({
            b.getNamedAttr("name", binding.get("name")),
            b.getNamedAttr("import_binding", b.getI64IntegerAttr(imported->second))});
    }
    (*body)->setAttr("sac.exports", b.getArrayAttr(exports));
    (*body)->setAttr("sac.import_bindings", b.getArrayAttr(imports));
    for (Operation &declaration : *body->getBody())
      if (isa<ac::StructOp, ac::EnumOp>(declaration) &&
          declaration.getAttr("ac.source_owner") == owner)
        if (auto origin = declaration.getAttrOfType<DictionaryAttr>("ac.origin"))
          authoredSites.push_back({declaration.getName().getIdentifier(),
                                   origin, declaration.getLoc(), {}});
    if (!authoredSites.empty())
      (*body)->setAttr(ac::detail::sourceSitesAttr,
                      ac::detail::encodeAuthoredSites(owner, authoredSites));
  } else {
    (*body)->setAttr("ac.exports", b.getArrayAttr(exports));
    (*body)->setAttr("ac.import_bindings", b.getArrayAttr(imports));
  }
  return std::move(body);
}

} // namespace

std::unique_ptr<SourceDeclarationContext> createSourceDeclarationContext(
    const CapturedSource &source, const SourceCompilationInputs &inputs,
    const SourceRuleWritesAnalysis &writes, Operation *transport) {
  // Declaration preparation is also available through direct analysis APIs,
  // where no PassManager has loaded producer dialect dependencies yet.
  transport->getContext()->getOrLoadDialect<func::FuncDialect>();
  transport->getContext()->getOrLoadDialect<arith::ArithDialect>();
  transport->getContext()->getOrLoadDialect<scf::SCFDialect>();
  return std::make_unique<SourceDeclarationContext>(std::make_unique<Importer>(
      source, inputs.owner, *inputs.headers, writes,
      [transport] { return transport->emitError(); },
      transport->hasAttr("sac.request")));
}

namespace {
class LowerPythonSourcePass
    : public PassWrapper<LowerPythonSourcePass, OperationPass<ModuleOp>> {
public:
  MLIR_DEFINE_EXPLICIT_INTERNAL_INLINE_TYPE_ID(LowerPythonSourcePass)
  LowerPythonSourcePass(DictionaryAttr owner,
                        const SourceHeaderRegistry &headers)
      : owner(owner), headers(&headers) {}
  LowerPythonSourcePass(const LowerPythonSourcePass &other)
      : PassWrapper(other), owner(other.owner), headers(other.headers) {}
  StringRef getArgument() const final { return "ac-lower-python-source"; }
  void getDependentDialects(DialectRegistry &registry) const override {
    registry.insert<ac::ACIRDialect, func::FuncDialect, arith::ArithDialect, scf::SCFDialect>();
  }
  void runOnOperation() override {
    auto transport = getOperation();
    bool structured = transport->hasAttr("sac.request");
    auto &bindings = getAnalysis<SourceMemoryBindingsAnalysis>();
    auto result = bindings.lower(owner, *headers);
    if (failed(result) ||
        (!structured && failed(::acir::normalizeSourceControlFlow(**result))) ||
        failed(verify(**result))) {
      signalPassFailure();
      return;
    }
    transport->setAttrs((*result)->getOperation()->getAttrs());
    transport->setLoc((*result)->getLoc());
    transport.getBody()->getOperations().clear();
    transport.getBody()->getOperations().splice(
        transport.getBody()->end(), (*result)->getBody()->getOperations());
  }

private:
  DictionaryAttr owner;
  const SourceHeaderRegistry *headers;
};
} // namespace
std::unique_ptr<Pass>
createLowerPythonSourcePass(DictionaryAttr owner,
                            const SourceHeaderRegistry &headers) {
  return std::make_unique<LowerPythonSourcePass>(owner, headers);
}

} // namespace acir::compiler::detail
