#ifndef PYCIRCUIT_DIALECT_GFIR_STRUCTUREDCLOCKED_H
#define PYCIRCUIT_DIALECT_GFIR_STRUCTUREDCLOCKED_H

#include "Dialect/ACIR/SourceCheckBudget.h"
#include "pycircuit/Dialect/GFIR/StructuredProgram.h"
#include "llvm/ADT/STLFunctionalExtras.h"

namespace acir::gfir::detail {

mlir::LogicalResult verifyAttributes(mlir::Operation *op,
                                     llvm::ArrayRef<llvm::StringRef> allowed);
bool isCombinational(mlir::Operation *op);
mlir::Value resolveRuleCapture(mlir::BlockArgument argument);
std::optional<uint64_t> loopOrdinalLimit(mlir::Value value);
mlir::LogicalResult verifyValueOperation(const ac::HardwareAnalysis &hardware,
                                         mlir::Operation *op,
                                         llvm::StringRef scope);
bool isStructuredLeaf(mlir::Type type, unsigned maxTableRank = 1);
mlir::FailureOr<StructuredWritePath>
describeStateFields(const ac::HardwareAnalysis &hardware,
                    ac::detail::SourceCheckBudget &budget, mlir::Type type,
                    mlir::ArrayAttr fields, mlir::Operation *site);
bool matchesSignature(CallOp call, mlir::FunctionType type);
bool hasGeneratedDomain(RootOp root);
mlir::LogicalResult verifyFifoPrimitive(PrimitiveOp primitive,
                                        const ac::HardwareAnalysis &hardware);
mlir::FailureOr<StructuredMemory>
describeRawMemory(PrimitiveOp primitive, const ac::HardwareAnalysis &hardware);
using ClockedCallBinder = llvm::function_ref<
    mlir::FailureOr<llvm::ArrayRef<StructuredChildState>>(StructuredClocked &)>;
using NestedCallBinder = llvm::function_ref<
    mlir::FailureOr<const StructuredMethodEffects *>(StructuredClocked &, CallOp)>;
mlir::FailureOr<StructuredClocked>
analyzeClocked(ModuleOp module, const ac::HardwareAnalysis &hardware,
               ac::detail::SourceCheckBudget &budget,
               NestedCallBinder bindNested, ClockedCallBinder bindCalls);
mlir::LogicalResult buildClockedChecks(ModuleOp module, StructuredClocked &plan,
                                      llvm::ArrayRef<StructuredDefinition> definitions,
                                      ac::detail::SourceCheckBudget &budget);

} // namespace acir::gfir::detail

#endif
