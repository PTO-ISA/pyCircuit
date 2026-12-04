#ifndef PYCIRCUIT_DIALECT_ACIR_SOURCEMETHODANALYSIS_H
#define PYCIRCUIT_DIALECT_ACIR_SOURCEMETHODANALYSIS_H

#include "mlir/IR/SymbolTable.h"
#include "pycircuit/Dialect/ACIR/ACIROps.h"
#include "pycircuit/Dialect/ACIR/HardwareAnalysis.h"
#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/FunctionExtras.h"
#include "llvm/ADT/SmallVector.h"
#include <optional>
namespace acir::ac {

using SourceModuleLookup =
    llvm::function_ref<mlir::Operation *(mlir::FlatSymbolRefAttr)>;

/// Compile-time Module reference contracts. Receivers retain declaration-relative
/// symbolic references until link resolves their actual allocation identities.
mlir::LogicalResult verifySourceReferenceParameters(mlir::Operation *module);
mlir::FailureOr<mlir::Operation *> resolveSourceReferenceReceiver(
    mlir::Operation *module, mlir::DictionaryAttr receiver,
    SourceModuleLookup lookup, mlir::Operation *site);
mlir::LogicalResult verifySourceReferenceBindings(
    mlir::Operation *module, mlir::Operation *callee, mlir::Attribute bindings,
    SourceModuleLookup lookup, mlir::Operation *site);

/// Shared queue configuration/type verification for native and imported owners.
mlir::LogicalResult verifySourceQueueConfiguration(
    mlir::Operation *lexicalModule, mlir::DictionaryAttr config,
    mlir::Type payloadType, mlir::Operation *diagnosticSite);
/// Contract rows retained in historical transaction-summary imports.
struct SourceMethodView {
  mlir::Operation *module = nullptr;
  mlir::DictionaryAttr row;

  mlir::FunctionType getFunctionType() const {
    return cast<mlir::FunctionType>(
        row.getAs<mlir::TypeAttr>("function_type").getValue());
  }

  unsigned getNumPublicResults() const {
    auto proposals = row.getAs<mlir::ArrayAttr>("ac.formal_proposals");
    return getFunctionType().getNumResults() -
           2 * (proposals ? proposals.size() : 0);
  }
};

/// Check the optional writable-formal mapping and its physical result suffix.
/// The ordinary parameter/result hardware constraints must also be verified.
mlir::LogicalResult
verifySourceMethodFormalProposals(const SourceMethodView &method,
                                  mlir::Operation *diagnosticSite);

/// Closed local schema for call owner bindings. A missing callee proposal
/// contract means external-header closure still has to establish membership.
/// An absent caller state inventory closes the retired lexical-state binding.
/// Actual SSA/current-candidate identity remains an invocation analysis proof.
mlir::LogicalResult verifySourceFormalOwnerBindings(
    mlir::Attribute raw, unsigned argumentCount,
    std::optional<mlir::ArrayAttr> calleeProposals,
    mlir::FunctionType callerSignature, mlir::ArrayAttr callerProposals,
    llvm::function_ref<bool(llvm::StringRef)> hasCallerState,
    mlir::Operation *diagnosticSite);

/// Closed declaration-relative selector in historical import metadata.
mlir::LogicalResult verifySourceRelativeReceiver(
    mlir::DictionaryAttr receiver, mlir::Operation *diagnosticSite);

/// Check closed schema and local scope without consulting provider bodies.
mlir::LogicalResult
verifySourceTransactionSummary(mlir::Operation *moduleDeclaration,
                               mlir::DictionaryAttr summary);

} // namespace acir::ac

#endif
