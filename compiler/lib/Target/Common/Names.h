#ifndef PYCIRCUIT_TARGET_COMMON_NAMES_H
#define PYCIRCUIT_TARGET_COMMON_NAMES_H

#include "Dialect/ACIR/ACIRSourceContracts.h"
#include "llvm/ADT/ArrayRef.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/ADT/StringRef.h"
#include "mlir/IR/BuiltinAttributes.h"

#include <string>

namespace acir::target {

// What a source owner contributes to names: the Python module it belongs to,
// the scope its definitions live in and the directory of its files.
struct SourceOwnerComponents {
  // The qualified Python module, for example "example.counter".
  std::string moduleName;
  // Package components, then those of the file path. A trailing __init__ is
  // dropped.
  llvm::SmallVector<std::string> namespaces;
  // Package components, then those of the file path without its extension.
  llvm::SmallVector<std::string> filePath;
};

// One identifier spelling for every output language. A plain name that no
// language reserves keeps its spelling; anything else becomes pyc_ followed
// by the hex bytes of the source name.
mlir::FailureOr<std::string>
legalizeIdentifier(llvm::StringRef source, ac::detail::EmitError emitError);

// The spelling legalizeIdentifier falls back to: pyc_ and the hex bytes of
// the source name. A backend uses it directly for a name that is unusable in
// one output language only.
std::string encodedIdentifier(llvm::StringRef source);

mlir::FailureOr<SourceOwnerComponents>
sourceOwnerComponents(mlir::DictionaryAttr owner,
                      ac::detail::EmitError emitError);

// The last component of a qualified symbol, spelled as one identifier.
mlir::FailureOr<std::string>
sourceDefinitionName(mlir::FlatSymbolRefAttr definition,
                     llvm::StringRef moduleName,
                     ac::detail::EmitError emitError);

mlir::FailureOr<std::string>
namespaceCppName(llvm::ArrayRef<std::string> components,
                 ac::detail::EmitError emitError);

// The path of a file below "sources/", such as "sources/pkg/dir/Counter.hpp".
mlir::FailureOr<std::string>
sourcePathName(llvm::ArrayRef<std::string> components,
               llvm::StringRef extension, ac::detail::EmitError emitError);

std::string join(llvm::ArrayRef<std::string> parts, llvm::StringRef separator);

} // namespace acir::target

#endif
