#include "SourceMemoryBindings.h"
#include "SourceDeclarationContext.h"
#include "SourceRuleWrites.h"
#include "mlir/IR/Diagnostics.h"
#include "mlir/Dialect/Func/IR/FuncOps.h"
#include "mlir/IR/OperationSupport.h"
#include "pycircuit/Dialect/ACIR/ACIRDialect.h"
#include "llvm/ADT/STLExtras.h"

using namespace mlir;
namespace acir::compiler::detail {
SourceMemoryBindingsAnalysis::SourceMemoryBindingsAnalysis(Operation *operation)
    : operation(operation), capture(operation->getAttr("ac.python_capture")) {}
SourceMemoryBindingsAnalysis::~SourceMemoryBindingsAnalysis() = default;
bool SourceMemoryBindingsAnalysis::matchesInputs(
    DictionaryAttr owner, const SourceHeaderRegistry &headers) const {
  if (!inputs || inputs->owner != owner ||
      operation->getAttr("ac.python_capture") != capture ||
      inputs->headerStorage.size() != headers.suppliedHeaders().size())
    return false;
  for (auto [snapshot, current] : llvm::zip(inputs->headerStorage,
                                           headers.suppliedHeaders())) {
    ModuleOp currentModule = current;
    if (!OperationEquivalence::isEquivalentTo(
            (*snapshot).getOperation(), currentModule.getOperation(),
            OperationEquivalence::IgnoreLocations))
      return false;
  }
  return true;
}
LogicalResult SourceMemoryBindingsAnalysis::initialize(
    DictionaryAttr owner, const SourceHeaderRegistry &headers,
    const SourceRuleWritesAnalysis &writes) {
  auto error = [&] { return operation->emitError(); };
  if (initialized) {
    if (!matchesInputs(owner, headers))
      return error() << "source binding analysis input identity changed";
    return success(valid);
  }
  initialized = true;
  // A valid capture plan may still require lowered owner-enable proofs.
  if (!writes.isPlanValid() || failed(ac::detail::verifySourceOwner(owner, error)))
    return failure();
  auto source = readSingleCapture(cast<ModuleOp>(operation), error);
  if (failed(source))
    return failure();
  if (owner.getAs<StringAttr>("path").getValue() != source->path)
    return error() << "source owner path must equal the captured source path";
  inputs = std::make_unique<SourceCompilationInputs>();
  inputs->owner = owner;
  SmallVector<ModuleOp> views;
  for (ModuleOp header : headers.suppliedHeaders()) {
    inputs->headerStorage.emplace_back(cast<ModuleOp>(header->clone()));
    views.push_back(*inputs->headerStorage.back());
  }
  auto registry =
      SourceHeaderRegistry::create(operation->getContext(), views, error);
  if (failed(registry))
    return failure();
  inputs->headers = std::make_unique<SourceHeaderRegistry>(std::move(*registry));
  declarations = createSourceDeclarationContext(*source, *inputs, writes, operation);
  valid = succeeded(declarations->prepare());
  return success(valid);
}
ArrayRef<MemoryCallPlan> SourceMemoryBindingsAnalysis::memoryCalls() const {
  return valid ? declarations->memoryCalls() : ArrayRef<MemoryCallPlan>();
}
ArrayRef<ModuleDomainPlan> SourceMemoryBindingsAnalysis::moduleDomains() const {
  return valid ? declarations->moduleDomains() : ArrayRef<ModuleDomainPlan>();
}
FailureOr<OwningOpRef<ModuleOp>> SourceMemoryBindingsAnalysis::lower(
    DictionaryAttr owner, const SourceHeaderRegistry &headers) {
  if (!initialized || !valid || consumed || !matchesInputs(owner, headers))
    return operation->emitError()
           << "source lowering requires the initialized, unchanged binding plan";
  consumed = true;
  return declarations->consume();
}
namespace {
class InferSourceBindingsPass
    : public PassWrapper<InferSourceBindingsPass, OperationPass<ModuleOp>> {
public:
  MLIR_DEFINE_EXPLICIT_INTERNAL_INLINE_TYPE_ID(InferSourceBindingsPass)
  InferSourceBindingsPass(DictionaryAttr owner, const SourceHeaderRegistry &headers)
      : owner(owner), headers(headers) {}
  InferSourceBindingsPass(const InferSourceBindingsPass &other)
      : PassWrapper(other), owner(other.owner), headers(other.headers) {}
  StringRef getArgument() const final { return "sac-infer-source-bindings"; }
  StringRef getDescription() const final {
    return "Resolve source allocation geometry, bindings and hidden domains";
  }
  void getDependentDialects(DialectRegistry &registry) const override {
    registry.insert<ac::ACIRDialect, func::FuncDialect>();
  }
  void runOnOperation() override {
    auto &analysis = getAnalysis<SourceMemoryBindingsAnalysis>();
    if (failed(analysis.initialize(owner, headers,
                                  getAnalysis<SourceRuleWritesAnalysis>()))) {
      signalPassFailure();
      return;
    }
    markAllAnalysesPreserved();
  }
private:
  DictionaryAttr owner;
  const SourceHeaderRegistry &headers;
};
} // namespace
std::unique_ptr<Pass> createInferSourceBindingsPass(
    DictionaryAttr owner, const SourceHeaderRegistry &headers) {
  return std::make_unique<InferSourceBindingsPass>(owner, headers);
}
} // namespace acir::compiler::detail
