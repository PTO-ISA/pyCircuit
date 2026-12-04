#ifndef PYCIRCUIT_HARDWARE_SOURCE_CHECKS_H
#define PYCIRCUIT_HARDWARE_SOURCE_CHECKS_H

#include "ACIRSourceContracts.h"
#include "pycircuit/Dialect/ACIR/HardwareAnalysis.h"
#include <functional>

namespace acir::ac::detail {
class SourceCheckBudget;
class SampledAdmissionValidation;
// The observation grammar (structure/spec/identity duplicates) and the
// source-effect placement walk are declared in ACIRSourceContracts.h and
// defined in the operations layer; this tier owns the bound-width hook and
// the check-plan entries.
mlir::LogicalResult verifySourceObservationWidths(
    const HardwareAnalysis &analysis, SourceObserveOp observe,
    const HardwareBindings &bindings);
/// Authenticate the physical route and lexical invocation prefixes in the
/// declared control, body-check and observation identity carriers. This does
/// not admit their complete metadata schemas: sampled admission's owning
/// parser/native entry must validate those before accepting the definition.
mlir::LogicalResult verifyRoutedRegistration(
    const HardwareAnalysis &analysis, RuleOp rule,
    const std::function<mlir::LogicalResult(uint64_t, mlir::Operation *)> &debit);
mlir::LogicalResult verifyTransactionReturns(
    const HardwareAnalysis &analysis,
    const std::function<mlir::LogicalResult(uint64_t, mlir::Operation *)> &debit);
struct ResolvedSourceEffectOwner {
  ModuleOp terminal;
  HardwareBindings bindings;
  llvm::SmallVector<InstanceOp> path;
};
mlir::LogicalResult verifySourceEffectSpan(
    const HardwareAnalysis &analysis, mlir::DictionaryAttr sourceOwner,
    mlir::ArrayAttr invocation, mlir::DictionaryAttr location,
    mlir::Operation *site,
    const std::function<mlir::LogicalResult(uint64_t, mlir::Operation *)> &debit);
mlir::FailureOr<ResolvedSourceEffectOwner> resolveSourceEffectOwner(
    const HardwareAnalysis &analysis, ModuleOp physical,
    const HardwareBindings &physicalBindings,
    mlir::DictionaryAttr registration, mlir::DictionaryAttr site,
    mlir::ArrayAttr invocation, mlir::DictionaryAttr location,
    mlir::Operation *diagnosticSite,
    const std::function<mlir::LogicalResult(uint64_t, mlir::Operation *)> &debit);
mlir::FailureOr<ResolvedSourceEffectOwner> resolveObservationOwner(
    const HardwareAnalysis &analysis, SourceObserveOp observe,
    const HardwareBindings &physicalBindings,
    const std::function<mlir::LogicalResult(uint64_t, mlir::Operation *)>
        &debit);
mlir::LogicalResult verifySourceCheckDependencies(
    const HardwareAnalysis &analysis,
    llvm::ArrayRef<std::pair<ModuleOp, HardwareBindings>> scopes,
    const std::function<mlir::LogicalResult(uint64_t, mlir::Operation *)>
        &debit);
mlir::FailureOr<llvm::SmallVector<HardwareCheckBinding>>
definitionSourceChecks(const HardwareAnalysis &analysis, ModuleOp definition,
                       const HardwareBindings &bindings,
                       SampledAdmissionValidation &validation,
                       SourceCheckBudget &budget);
bool sameHardwareBindings(const HardwareBindings &lhs,
                          const HardwareBindings &rhs);
mlir::LogicalResult
verifySourceExpectOperation(const HardwareAnalysis &analysis,
                            SourceExpectOp expect,
                            const HardwareBindings &bindings);
mlir::FailureOr<HardwareBindings>
resolveHardwareRootBindings(const HardwareAnalysis &analysis);
mlir::FailureOr<HardwareBindings> resolveHardwareEntryBindings(
    const HardwareAnalysis &analysis, mlir::DictionaryAttr entry);
mlir::FailureOr<HardwareBindings>
resolveHardwareLogicalRootBindings(const HardwareAnalysis &analysis);
} // namespace acir::ac::detail
#endif
