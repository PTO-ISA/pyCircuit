#ifndef PYCIRCUIT_TARGET_GFIRTOCPP_SUPPORT_CPPSUPPORT_H
#define PYCIRCUIT_TARGET_GFIRTOCPP_SUPPORT_CPPSUPPORT_H

#include "Target/Common/Names.h"
#include "Target/GFIRToCpp/Model/CppModel.h"
#include "mlir/IR/Attributes.h"

#include <cstdint>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace acir::gfir_to_cpp {

// Where the generated project keeps its shared support header.
inline constexpr llvm::StringRef kSupportPath = "model_support.hpp";

// Which condition an ac.bits width fails: the type is not ac.bits, its width
// is not a literal, or the literal is not in 1..64.
enum class WidthFlaw : std::uint8_t {
  None,
  NotBits,
  NotLiteral,
  OutsideRange,
};

// The width of an ac.bits type whose width is a literal in 1..64, with the
// first condition that fails otherwise.
std::pair<std::optional<unsigned>, WidthFlaw> bitsWidthOf(mlir::Type type);
// The value of a bits constant attribute, when it is known and fits 64 bits.
std::optional<std::uint64_t> literalInteger(mlir::Attribute value);
// Text as a C++ string literal.
std::string cppString(llvm::StringRef text);
// One component of an instance path, as a consumer reads it. The components
// are joined with '/', so every byte that is not a plain identifier character
// is written as %HH; a plain name reads as itself.
std::string pathComponent(llvm::StringRef name);
// Check generated names against macros in the including translation unit.
std::vector<std::string> designIdentifiers(const CppModel &model);

// Fixed members whose names would collide with a module class name.
bool isGeneratedMember(llvm::StringRef name);
// Namespaces the generated files open or use. A design may not define its
// modules inside one of them.
bool isReservedNamespace(llvm::StringRef name);
// A name of the C library that the generated system translation unit has at
// global scope. The top-level namespace of a design may not share it: the C
// headers redeclare such a name as a function.
bool isCLibraryGlobalName(llvm::StringRef name);

// Why the preprocessor replaces a name before C++ name lookup.
enum class MacroKind {
  None,
  // A macro the C++ standard defines for a header the generated code
  // includes.
  HeaderMacro,
  // The GFSIM Runtime and pyCircuit name their macros in these prefixes.
  ReservedPrefix,
};
// Whether a name is a macro the emitter knows. It knows the standard's; a
// macro of the toolchain is found by the support header it generates.
MacroKind macroKind(llvm::StringRef name);

std::string emitRuntimeSupport(const CppModel &model);

// Root-level parallel task storage emitted only for parallel modules.
std::string emitParallelSupport();

} // namespace acir::gfir_to_cpp

#endif
