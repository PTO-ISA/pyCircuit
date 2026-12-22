#ifndef PYCIRCUIT_DIALECT_ACIR_HARDWAREPACKEDWIDTH_H
#define PYCIRCUIT_DIALECT_ACIR_HARDWAREPACKEDWIDTH_H

#include "pycircuit/Analysis/Common/PackedLayout.h"
#include "pycircuit/Analysis/Common/StaticExpression.h"
#include "pycircuit/Dialect/ACIR/ACIROps.h"
#include "mlir/IR/BuiltinOps.h"
#include "llvm/ADT/ArrayRef.h"
#include "llvm/ADT/FunctionExtras.h"
#include "llvm/ADT/StringRef.h"
#include <cstdint>
#include <utility>

namespace acir::ac {
namespace detail {

/// The nominal-declaration and static-evaluation queries the shared
/// packed-width core needs (r8 review): HardwareAnalysis supplies the
/// binding-aware occurrence resolution, and the transactional closed-payload
/// verifier supplies the same package under an empty binding context. One
/// core, two resolvers; the concrete resolvers live in their TUs.
class PackedWidthResolver {
public:
  virtual ~PackedWidthResolver() = default;
  virtual mlir::ModuleOp getPackage() const = 0;
  virtual mlir::Operation *lookupDefinition(llvm::StringRef name) const = 0;
  virtual StructOp lookupStruct(StructType type) const = 0;
  virtual mlir::FailureOr<EnumDefinitionView>
  resolveEnum(EnumType type, mlir::Operation *site) const = 0;
  /// Compute once, returning a normalized expression if still symbolic.
  /// Errors on the demanded path propagate even in a template.
  mlir::FailureOr<analysis::StaticResult>
  tryEvaluateStatic(mlir::Attribute expression, const HardwareBindings &bindings,
                    mlir::Operation *site) const;
  /// Strict uses require a concrete result from the same query.
  mlir::FailureOr<mlir::Attribute>
  evaluateStatic(mlir::Attribute expression, const HardwareBindings &bindings,
                 mlir::Operation *site) const;
  /// Also accepts shape arrays and view parameter dictionaries.
  mlir::FailureOr<bool>
  areStaticsResolved(mlir::Attribute value, const HardwareBindings &bindings,
                     mlir::Operation *site) const;
  mlir::FailureOr<analysis::ResolvedType>
  getResolvedType(mlir::Type type, const HardwareBindings &bindings,
                  mlir::Operation *site) const;
  mlir::FailureOr<mlir::Type>
  resolveType(mlir::Type type, const HardwareBindings &bindings,
              mlir::Operation *site) const;
  /// Borrowed results live for the lifetime of this package analysis.
  mlir::FailureOr<const analysis::PackedLayout *>
  getLayout(mlir::Type type, const HardwareBindings &bindings,
            mlir::Operation *site) const;
  mlir::FailureOr<const analysis::TableShape *>
  getShapeInfo(mlir::ArrayAttr shape, const HardwareBindings &bindings,
               mlir::Operation *site) const;
  mlir::FailureOr<const analysis::TableShape *>
  getShapeInfo(TableType table, const HardwareBindings &bindings,
               mlir::Operation *site) const;
  mlir::FailureOr<uint64_t>
  getPackedWidth(mlir::Type type, const HardwareBindings &bindings,
                 mlir::Operation *site) const;

protected:
  mlir::FailureOr<analysis::ResolvedType>
  resolveInScope(mlir::Type type, const HardwareBindings &bindings,
                 const analysis::BindingKey &scope, mlir::Operation *site) const;

private:
  mlir::FailureOr<analysis::StaticResult>
  resolveStaticInScope(StaticExprAttr expression, const HardwareBindings &bindings,
                       const analysis::BindingKey &scope,
                       mlir::Operation *site) const;
  mutable analysis::StaticExpressionAnalysis statics;
  mutable analysis::TypeResolution types;
  mutable analysis::PackedLayoutAnalysis layouts;
};

/// Substitute static actuals without changing immutable source provenance.
mlir::Attribute
substituteHardwareAttribute(mlir::Attribute attribute,
                            const HardwareBindings &bindings);
/// A mathematical nonnegative (positive when requested) u64 hardware static.
mlir::FailureOr<uint64_t>
naturalHardwareStatic(mlir::Attribute attribute, mlir::Operation *site,
                      bool positive);
/// Nominal enum resolution shared by both resolvers: package lookup plus the
/// declaration grammar homed with the EnumOp verifier.
mlir::FailureOr<EnumDefinitionView>
resolveNominalEnum(EnumType type, mlir::Operation *site,
                   llvm::function_ref<mlir::Operation *(llvm::StringRef)>
                       lookupDefinition);
/// Compatibility entry for callers of the old detail-level query.
mlir::FailureOr<uint64_t>
packedHardwareWidth(const PackedWidthResolver &resolver, mlir::Type type,
                    const HardwareBindings &bindings, mlir::Operation *site);

} // namespace detail
} // namespace acir::ac
#endif
