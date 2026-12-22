#ifndef ACIR_LIB_DIALECT_ACIR_ACIRSOURCECONTRACTS_H
#define ACIR_LIB_DIALECT_ACIR_ACIRSOURCECONTRACTS_H

#include "pycircuit/Dialect/ACIR/ACIRAttributes.h"

#include "mlir/IR/BuiltinAttributes.h"
#include "mlir/IR/BuiltinOps.h"
#include "mlir/IR/Diagnostics.h"
#include "llvm/ADT/FunctionExtras.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/ADT/StringMap.h"

#include <cstdint>
#include <utility>

namespace acir::ac {
class HardwareAnalysis;
struct HardwareBindings;
class ModuleImportOp;
class ModuleOp;
class SourceObserveOp;
} // namespace acir::ac

namespace acir::ac {
class EnumOp;
struct EnumDefinitionView;
/// Enum declaration grammar validation shared by EnumOp::verify (ops) and
/// resolveEnum (analysis).
mlir::FailureOr<EnumDefinitionView>
validateEnumDeclaration(EnumOp declaration, mlir::Operation *site);
} // namespace acir::ac


namespace acir::ac::detail {
// Table shape grammar shared by the type verifier (core) and the
// collection operation verifiers (ops layer).
mlir::LogicalResult shapeSchema(mlir::ArrayAttr shape,
                                llvm::function_ref<mlir::InFlightDiagnostic()> error);

using EmitError = llvm::function_ref<mlir::InFlightDiagnostic()>;

/// Both literal schema checks and concrete layouts enforce this same limit.
mlir::FailureOr<uint64_t> appendTableExtent(MathIntAttr value,
                                            uint64_t &product, EmitError error);

// Queue geometry keeps the usual signless i64 representation and uses ui64
// for the portion of the supported range above INT64_MAX.
inline bool isPositiveQueueSize(mlir::IntegerAttr size) {
  if (!size || size.getValue().isZero())
    return false;
  auto type = mlir::dyn_cast<mlir::IntegerType>(size.getType());
  return type && type.getWidth() == 64 &&
         (type.isUnsigned() ||
          (type.isSignless() && !size.getValue().isNegative()));
}

// Observation grammar shared by the native SourceObserveOp and ModuleOp
// verifiers (ops layer, where these are defined) and the staged check-plan
// tier, which re-runs the structure before resolving the observation owner.
struct ObservationLocalKey {
  mlir::DictionaryAttr identity;
  mlir::DictionaryAttr owner;
  mlir::ArrayAttr flattenedPath;
  mlir::StringAttr reportName;
};
/// Statement Method/transaction bodies own source-effect placement; every
/// other region owner (including guards and pure helpers) never acquires it.
mlir::LogicalResult verifySourceObservationStructure(SourceObserveOp observe);
mlir::LogicalResult verifySourceObservationSpec(mlir::StringAttr kind,
                                                mlir::DictionaryAttr spec,
                                                uint64_t valueCount,
                                                EmitError emitError);
mlir::LogicalResult verifyModuleObservationIdentities(mlir::Operation *module);

// Implementation storage for common small static-expression grammars, not an
// admission limit. The source closure preflight accounts for this same storage.
inline constexpr unsigned staticGrammarInlineBuckets = 16;

// Typed effects are verified intermediate IR, not published or final hardware.
// Inspect operation kinds without recursively traversing raw attribute/type
// graphs or imposing transaction-analysis limits on ordinary hardware.
mlir::Operation *findUnloweredTransaction(mlir::Operation *root);
mlir::LogicalResult verifyNoUnloweredTransactions(mlir::Operation *root);
bool isCombinationalHardwareOperation(mlir::Operation *operation);
// The source circuit can explicitly instantiate these two catalog registers.
// Verify the resolved pin contract separately before lowering.
bool isExplicitRegisterImport(ModuleImportOp imported);
bool isExplicitMemoryImport(ModuleImportOp imported);
bool isExplicitStorageImport(ModuleImportOp imported);
// Validate every closed layout constraint while retaining only well-scoped
// Integer-formal dependencies until occurrence binding. Reports concreteness
// separately so a template declaration cannot establish executable validity.
mlir::LogicalResult verifySourceTemplateType(
    const HardwareAnalysis &analysis, mlir::Type type,
    const HardwareBindings &bindings, mlir::Operation *site,
    bool *concrete = nullptr);

// Existing source-state initializer grammar, also used to prove physical
// elaboration initialization under each actual storage binding. Pass a
// budget to charge the per-operation DAG traversal when the caller runs
// inside the bounded source-check plan; native verification passes none.
class SourceCheckBudget;
mlir::LogicalResult verifyClosedStateInitializer(
    const HardwareAnalysis &analysis, mlir::Value initial,
    const HardwareBindings &bindings, mlir::Operation *site,
    SourceCheckBudget *budget = nullptr);

// Optional source-call authority on existing hardware module declarations.
mlir::LogicalResult verifyModuleSourceCallContract(mlir::Operation *owner);
mlir::LogicalResult verifyModuleSignature(mlir::Operation *declaration);
mlir::LogicalResult verifyModuleImportSummarySelection(ModuleImportOp imported);

// Callable constraints resolve hardware in the lexical module; diagnostics
// belong to the module or Method whose source contract is being checked.
enum class SourceCallWidthMode { Concrete, SymbolicFixedBits };
mlir::LogicalResult verifySourceCallHardwareConstraint(
    mlir::Attribute raw, mlir::Type physical, const HardwareAnalysis &analysis,
    mlir::Operation *lexicalModule, mlir::Operation *diagnosticOperation,
    llvm::StringRef description,
    SourceCallWidthMode widthMode = SourceCallWidthMode::Concrete);
// Shared nominal field schema. Only Boolean fields extend the legacy physical
// descriptor with an authoritative source constraint.
mlir::LogicalResult verifyNominalStructField(
    mlir::Attribute raw, const HardwareAnalysis &analysis,
    mlir::Operation *lexicalModule, mlir::Operation *diagnosticOperation);
mlir::LogicalResult verifyRequiredSourceParameter(
    mlir::Attribute raw, mlir::StringAttr expectedName,
    mlir::DictionaryAttr sourceOwner, mlir::FlatSymbolRefAttr definition,
    mlir::Operation *diagnosticOperation, llvm::StringRef description);
mlir::LogicalResult verifyRequiredSourceParameter(
    mlir::Attribute raw, mlir::StringAttr expectedName,
    mlir::Operation *lexicalModule, mlir::Operation *diagnosticOperation,
    llvm::StringRef description);

// Resolve a branch payload only after bounded validation of its nominal
// closure.
mlir::FailureOr<mlir::Type> resolveSourceBranchResultType(
    mlir::Type actualType, const HardwareAnalysis &analysis,
    const HardwareBindings &lexicalBindings, mlir::Operation *diagnosticSite,
    llvm::function_ref<mlir::LogicalResult(uint64_t workUnits,
                                           uint64_t allocationBytes)>
        charge);

// Validate original hardware syntax against its lexical module inventories.
// Bound forwarded actuals are resolved separately by HardwareAnalysis.
mlir::LogicalResult verifyHardwareAttributeScope(mlir::Attribute attribute,
                                                 mlir::Operation *owner);
mlir::LogicalResult verifyHardwareTypeScope(mlir::Type type,
                                            mlir::Operation *owner);

mlir::DictionaryAttr declarationSourceOwner(mlir::Operation *operation);
bool hasCompactStructuredSource(mlir::Operation *operation);
bool hasQualifiedDeclarationIdentityForOwner(mlir::Operation *operation,
                                             mlir::DictionaryAttr owner);
mlir::LogicalResult verifyOriginDefinition(mlir::DictionaryAttr origin,
                                           mlir::FlatSymbolRefAttr expected,
                                           llvm::StringRef description,
                                           EmitError emitError);
mlir::LogicalResult verifyNamespaceRecordShapes(
    mlir::ModuleOp unit, mlir::ArrayAttr interfaces, mlir::ArrayAttr exports,
    mlir::ArrayAttr importBindings, EmitError emitError);
mlir::LogicalResult verifyRetainedNamespaceTargets(
    mlir::DictionaryAttr owner, mlir::ArrayAttr exports,
    mlir::ArrayAttr importBindings,
    const llvm::StringMap<mlir::Operation *> &declarations, EmitError emitError);
mlir::LogicalResult
verifyNamespaceTargetCategory(mlir::Operation *declaration,
                              mlir::FlatSymbolRefAttr target,
                              EmitError emitError);

mlir::LogicalResult verifyDeclarationMetadata(mlir::Operation *operation,
                                              mlir::DictionaryAttr owner,
                                              mlir::DictionaryAttr origin,
                                              mlir::StringAttr role);

enum class ExpectedTypeKind { Logical, Static };

struct ResolvedRecordView {
  mlir::FlatSymbolRefAttr symbol;
  llvm::SmallVector<mlir::DictionaryAttr> fieldLogicalTypes;
};

using RecordResolver = llvm::function_ref<mlir::FailureOr<ResolvedRecordView>(
    mlir::FlatSymbolRefAttr)>;

mlir::FailureOr<MathIntAttr> parseMathIntAttr(mlir::MLIRContext *context,
                                              llvm::StringRef spelling,
                                              EmitError emitError);

mlir::FailureOr<uint64_t> decodeU64(mlir::IntegerAttr value,
                                    llvm::StringRef description,
                                    EmitError emitError);
mlir::FailureOr<uint32_t> decodeU32(mlir::IntegerAttr value,
                                    llvm::StringRef description,
                                    EmitError emitError);

mlir::LogicalResult verifySourceSpan(mlir::DictionaryAttr value,
                                     EmitError emitError);
mlir::LogicalResult verifySourceGuardLocation(mlir::DictionaryAttr location,
                                              mlir::DictionaryAttr sourceOwner,
                                              EmitError emitError);
mlir::LogicalResult verifySourceEffectMetadata(mlir::DictionaryAttr occurrence,
                                               mlir::DictionaryAttr location,
                                               mlir::Operation *lexicalModule,
                                               EmitError emitError);

// Intrinsic immutable grammar only; no lexical-owner or source admission fact.
bool isVerifiedOccurrenceGrammar(mlir::DictionaryAttr value);
bool isVerifiedSourceSpanGrammar(mlir::DictionaryAttr value);
void rememberVerifiedSourceSpanGrammar(mlir::DictionaryAttr value);
std::pair<uint64_t, uint64_t>
sourceSpanGrammarCacheShape(mlir::MLIRContext *context);
bool isVerifiedStaticExpressionGrammar(mlir::DictionaryAttr value);
void rememberVerifiedStaticExpressionGrammar(mlir::DictionaryAttr value);
std::pair<uint64_t, uint64_t>
staticExpressionGrammarCacheShape(mlir::MLIRContext *context);
std::pair<uint64_t, uint64_t>
occurrenceGrammarCacheShape(mlir::MLIRContext *context);

mlir::LogicalResult verifyPathComponent(mlir::DictionaryAttr value,
                                        EmitError emitError);

mlir::LogicalResult verifySite(mlir::DictionaryAttr value, EmitError emitError);

mlir::LogicalResult verifyLogicalTypeStructure(mlir::DictionaryAttr value,
                                               EmitError emitError);
mlir::LogicalResult verifyStaticTypeStructure(mlir::DictionaryAttr value,
                                              EmitError emitError);
mlir::LogicalResult verifyStaticValueStructure(mlir::DictionaryAttr value,
                                               EmitError emitError);
mlir::LogicalResult verifyDefaultStructure(mlir::DictionaryAttr value,
                                           EmitError emitError);

mlir::LogicalResult verifyTypeResolved(mlir::DictionaryAttr type,
                                       ExpectedTypeKind kind,
                                       RecordResolver resolver,
                                       EmitError emitError);

mlir::LogicalResult verifyStaticValueMatchesType(
    mlir::DictionaryAttr value, mlir::DictionaryAttr expectedType,
    ExpectedTypeKind kind, RecordResolver resolver, EmitError emitError);

mlir::LogicalResult verifyDefaultMatchesType(mlir::DictionaryAttr defaultValue,
                                             mlir::DictionaryAttr expectedType,
                                             ExpectedTypeKind kind,
                                             RecordResolver resolver,
                                             EmitError emitError);

mlir::LogicalResult verifySourceOwner(mlir::DictionaryAttr value,
                                      EmitError emitError);
mlir::LogicalResult verifyExpansionFrame(mlir::DictionaryAttr value,
                                         EmitError emitError);
mlir::LogicalResult verifyOccurrence(mlir::DictionaryAttr value,
                                     EmitError emitError);
mlir::LogicalResult verifySpecKey(mlir::DictionaryAttr value,
                                  EmitError emitError);
mlir::LogicalResult verifyValueID(mlir::DictionaryAttr value,
                                  EmitError emitError);
mlir::LogicalResult verifyUseID(mlir::DictionaryAttr value,
                                EmitError emitError);
mlir::LogicalResult verifyCheckID(mlir::DictionaryAttr value,
                                  EmitError emitError);
mlir::LogicalResult verifyFlattenedObservationPath(mlir::ArrayAttr path,
                                                    EmitError emitError);
mlir::LogicalResult verifyObservationID(mlir::DictionaryAttr value,
                                        EmitError emitError);
mlir::LogicalResult verifyProofScope(mlir::DictionaryAttr value,
                                     EmitError emitError);
mlir::LogicalResult verifyOwnerRef(mlir::DictionaryAttr value,
                                   EmitError emitError);
mlir::LogicalResult verifyStateID(mlir::DictionaryAttr value,
                                  EmitError emitError);
mlir::LogicalResult verifyStateRef(mlir::DictionaryAttr value,
                                   EmitError emitError);

// Total structural order for attributes admitted by closed source identity
// schemas. Callers must verify the enclosing Occurrence or StateRef first.
int compareClosedSourceStructure(mlir::Attribute left, mlir::Attribute right);
} // namespace acir::ac::detail

#endif // ACIR_LIB_DIALECT_ACIR_ACIRSOURCECONTRACTS_H
