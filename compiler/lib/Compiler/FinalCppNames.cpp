#include "FinalCppNames.h"
#include "Target/Common/Names.h"

#include "mlir/IR/Operation.h"

#include "llvm/ADT/SmallVector.h"
#include "llvm/ADT/StringSet.h"

#include <cstdint>

using namespace mlir;

namespace acir::compiler {

LogicalResult CppNameScope::insert(StringRef name, Operation *site) {
  SmallVector<StringRef> parts;
  name.drop_front(2).split(parts, "::");
  std::string prefix;
  for (size_t i = 0; i + 1 < parts.size(); ++i) {
    prefix += "::" + parts[i].str();
    if (types.contains(prefix))
      return site->emitOpError() << "emitted hardware name collision";
    namespaces.insert(prefix);
  }
  if (namespaces.contains(name) || !types.insert(name).second)
    return site->emitOpError() << "emitted hardware name collision";
  return success();
}

FailureOr<uint32_t> readCodePoint(StringRef text, size_t &offset,
                                  ac::detail::EmitError emitError) {
  const auto *bytes = reinterpret_cast<const uint8_t *>(text.data());
  uint8_t first = bytes[offset];
  unsigned length = first < 0x80             ? 1
                    : (first & 0xe0) == 0xc0 ? 2
                    : (first & 0xf0) == 0xe0 ? 3
                    : (first & 0xf8) == 0xf0 ? 4
                                             : 0;
  if (!length || offset + length > text.size())
    return emitError() << "source name contains invalid UTF-8";
  uint32_t value = first & (length == 1   ? 0x7f
                            : length == 2 ? 0x1f
                            : length == 3 ? 0x0f
                                          : 0x07);
  for (unsigned index = 1; index < length; ++index) {
    uint8_t byte = bytes[offset + index];
    if ((byte & 0xc0) != 0x80)
      return emitError() << "source name contains invalid UTF-8";
    value = (value << 6) | (byte & 0x3f);
  }
  if ((length == 2 && value < 0x80) || (length == 3 && value < 0x800) ||
      (length == 4 && value < 0x10000) || value > 0x10ffff ||
      (value >= 0xd800 && value <= 0xdfff))
    return emitError() << "source name contains invalid UTF-8";
  offset += length;
  return value;
}

// The naming rules live in Target/Common. These keep the hardware emitters'
// spelling and signatures unchanged.
FailureOr<std::string> legalizeIdentifier(StringRef source,
                                          ac::detail::EmitError emitError) {
  return acir::target::legalizeIdentifier(source, emitError);
}

FailureOr<CppOwnerComponents>
sourceOwnerComponents(DictionaryAttr owner, ac::detail::EmitError emitError) {
  auto components = acir::target::sourceOwnerComponents(owner, emitError);
  if (failed(components))
    return failure();
  CppOwnerComponents result;
  result.moduleName = std::move(components->moduleName);
  result.namespaces = std::move(components->namespaces);
  result.filePath = std::move(components->filePath);
  return result;
}

FailureOr<std::string> sourceDefinitionName(FlatSymbolRefAttr definition,
                                            StringRef moduleName,
                                            ac::detail::EmitError emitError) {
  return acir::target::sourceDefinitionName(definition, moduleName, emitError);
}

FailureOr<std::string> namespaceCppName(ArrayRef<std::string> components,
                                        ac::detail::EmitError emitError) {
  return acir::target::namespaceCppName(components, emitError);
}

FailureOr<std::string> sourcePathName(ArrayRef<std::string> components,
                                      StringRef extension,
                                      ac::detail::EmitError emitError) {
  return acir::target::sourcePathName(components, extension, emitError);
}

std::string join(ArrayRef<std::string> parts, StringRef separator) {
  return acir::target::join(parts, separator);
}

} // namespace acir::compiler
