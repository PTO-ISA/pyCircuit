#ifndef ACIR_LIB_COMPILER_SOURCEUNIT_H
#define ACIR_LIB_COMPILER_SOURCEUNIT_H

#include "Dialect/ACIR/ACIRSourceContracts.h"
#include "pycircuit/Dialect/ACIR/ACIROps.h"

#include "mlir/Dialect/Func/IR/FuncOps.h"
#include "mlir/IR/BuiltinOps.h"
#include "llvm/ADT/ArrayRef.h"
#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/ADT/StringMap.h"

#include <optional>
#include <string>

namespace acir::compiler {

struct SourceUnitArtifacts {
  mlir::OwningOpRef<mlir::ModuleOp> body;
  mlir::OwningOpRef<mlir::ModuleOp> interface;
};

// One immutable module declaration admitted by the source interface registry.
// Ordinary declarations are owned by their published source header. Standard
// leaves are owned by the registry's closed builtin catalog; callers must use
// `isTrustedBuiltin` rather than trusting primitive-looking attributes.
struct ModuleInterfaceView {
  ac::ModuleImportOp declaration;
  mlir::FlatSymbolRefAttr symbol;
  mlir::DictionaryAttr sourceOwner;
  mlir::ArrayAttr parameters;
  mlir::FunctionType functionType;
  mlir::ArrayAttr typeParameters;
  mlir::ArrayAttr inputNames;
  mlir::ArrayAttr outputNames;
  mlir::StringAttr semanticKind;
  mlir::ArrayAttr outputDependencies;
  mlir::DictionaryAttr transactionSummary;
  mlir::StringAttr builtinKind;
  mlir::StringAttr sourceReturnForm;
  mlir::ArrayAttr sourceParameters;
  mlir::ArrayAttr sourceResultConstraints;
  mlir::DictionaryAttr domainInputs;

  explicit operator bool() const { return static_cast<bool>(declaration); }
  bool isBuiltin() const { return static_cast<bool>(builtinKind); }
  bool hasSourceCallContract() const {
    return static_cast<bool>(sourceReturnForm);
  }
};

class SourceHeaderRegistry {
public:
  static mlir::FailureOr<SourceHeaderRegistry>
  create(llvm::ArrayRef<mlir::ModuleOp> headers,
         ac::detail::EmitError emitError);
  static mlir::FailureOr<SourceHeaderRegistry>
  create(mlir::MLIRContext *context, llvm::ArrayRef<mlir::ModuleOp> headers,
         ac::detail::EmitError emitError, bool structured = false);

  mlir::FailureOr<ac::detail::ResolvedRecordView>
  resolveRecord(mlir::FlatSymbolRefAttr symbol) const;

  ac::TypeAliasOp lookupAlias(mlir::FlatSymbolRefAttr symbol) const;
  ac::StructOp lookupRecord(mlir::FlatSymbolRefAttr symbol) const;
  mlir::func::FuncOp lookupHelper(mlir::FlatSymbolRefAttr symbol) const;
  mlir::Operation *lookupDeclaration(mlir::FlatSymbolRefAttr canonical) const;
  ModuleInterfaceView lookupModule(mlir::FlatSymbolRefAttr canonical) const;
  // A module published by a SAC interface as `sac.module.import`.
  mlir::Operation *
  lookupStructuredModule(mlir::FlatSymbolRefAttr symbol) const;
  ModuleInterfaceView lookupBuiltin(llvm::StringRef kind) const;
  bool isTrustedBuiltin(ac::ModuleImportOp declaration) const;
  mlir::LogicalResult verifyModuleImport(ac::ModuleImportOp declaration,
                                         ac::detail::EmitError emitError) const;
  mlir::DictionaryAttr ownerForModule(llvm::StringRef moduleName) const;
  mlir::FlatSymbolRefAttr lookupExport(llvm::StringRef moduleName,
                                       llvm::StringRef sourceName) const;
  mlir::ArrayAttr interfacesForModule(llvm::StringRef moduleName) const;
  llvm::ArrayRef<mlir::ModuleOp> suppliedHeaders() const { return headers_; }

private:
  mlir::OwningOpRef<mlir::ModuleOp> builtinCatalog_;
  llvm::SmallVector<mlir::ModuleOp> headers_;
  llvm::DenseMap<mlir::Attribute, mlir::Operation *> authorities_;
  llvm::DenseMap<mlir::Attribute, ac::TypeAliasOp> aliases_;
  llvm::DenseMap<mlir::Attribute, ac::StructOp> records_;
  llvm::DenseMap<mlir::Attribute, mlir::func::FuncOp> helpers_;
  llvm::DenseMap<mlir::Attribute, ac::ModuleImportOp> modules_;
  llvm::DenseMap<mlir::Attribute, mlir::Operation *> structuredModules_;
  llvm::StringMap<ac::ModuleImportOp> builtins_;
  llvm::StringMap<mlir::DictionaryAttr> moduleOwners_;
  llvm::StringMap<mlir::ArrayAttr> interfaceClosures_;
  llvm::StringMap<mlir::FlatSymbolRefAttr> exports_;
};

} // namespace acir::compiler

#endif // ACIR_LIB_COMPILER_SOURCEUNIT_H
