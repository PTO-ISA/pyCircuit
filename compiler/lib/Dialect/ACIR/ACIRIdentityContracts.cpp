#include "ACIRSourceContracts.h"
#include "mlir/IR/MLIRContext.h"
#include "pycircuit/Dialect/ACIR/GrammarCacheHost.h"

#include "llvm/ADT/APSInt.h"
#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/ADT/Twine.h"
#include "llvm/Support/ErrorHandling.h"
#include "llvm/Support/Path.h"

#include <algorithm>
#include <cstddef>

using namespace mlir;

namespace acir::ac::detail {
// Only grammar successes are retained; owner/source checks stay with callers.
// The memos live on the dialect-registered GrammarCacheHost interface, so the
// cache keeps the dialect's (context's) lifetime without typed dialect lookup.
struct OccurrenceGrammarMemoAccess {
  static GrammarCacheHost *host(MLIRContext *context) {
    auto *dialect = context ? context->getLoadedDialect("ac") : nullptr;
    return dialect ? dialect->getRegisteredInterface<GrammarCacheHost>()
                   : nullptr;
  }
  static bool containsSpan(DictionaryAttr value) {
    auto *cache = host(value ? value.getContext() : nullptr);
    if (!cache) return false;
    std::lock_guard<std::mutex> lock(cache->cache().mutex);
    return cache->cache().verifiedSourceSpanGrammars.contains(value);
  }
  static void rememberSpan(DictionaryAttr value) {
    auto *cache = host(value.getContext());
    if (!cache) return;
    std::lock_guard<std::mutex> lock(cache->cache().mutex);
    cache->cache().verifiedSourceSpanGrammars.insert(value);
  }
  static std::pair<uint64_t, uint64_t> spanShape(MLIRContext *context) {
    auto *cache = host(context);
    if (!cache) return {0, 0};
    std::lock_guard<std::mutex> lock(cache->cache().mutex);
    return {cache->cache().verifiedSourceSpanGrammars.size(),
            cache->cache().verifiedSourceSpanGrammars.getMemorySize() /
                sizeof(DictionaryAttr)};
  }
  static bool containsStatic(DictionaryAttr value) {
    auto *cache = host(value ? value.getContext() : nullptr);
    if (!cache) return false;
    std::lock_guard<std::mutex> lock(cache->cache().mutex);
    return cache->cache().verifiedStaticExpressionGrammars.contains(value);
  }
  static void rememberStatic(DictionaryAttr value) {
    auto *cache = host(value.getContext());
    if (!cache) return;
    std::lock_guard<std::mutex> lock(cache->cache().mutex);
    cache->cache().verifiedStaticExpressionGrammars.insert(value);
  }
  static std::pair<uint64_t, uint64_t> staticShape(MLIRContext *context) {
    auto *cache = host(context);
    if (!cache) return {0, 0};
    std::lock_guard<std::mutex> lock(cache->cache().mutex);
    return {cache->cache().verifiedStaticExpressionGrammars.size(),
            cache->cache().verifiedStaticExpressionGrammars.getMemorySize() /
                sizeof(DictionaryAttr)};
  }
  static bool contains(DictionaryAttr value) {
    auto *cache = host(value ? value.getContext() : nullptr);
    if (!cache) return false;
    std::lock_guard<std::mutex> lock(cache->cache().mutex);
    return cache->cache().verifiedOccurrenceGrammars.contains(value);
  }
  static void remember(DictionaryAttr value) {
    auto *cache = host(value.getContext());
    if (!cache) return;
    std::lock_guard<std::mutex> lock(cache->cache().mutex);
    cache->cache().verifiedOccurrenceGrammars.insert(value);
  }
  static std::pair<uint64_t, uint64_t> shape(MLIRContext *context) {
    auto *cache = host(context);
    if (!cache) return {0, 0};
    std::lock_guard<std::mutex> lock(cache->cache().mutex);
    return {cache->cache().verifiedOccurrenceGrammars.size(),
            cache->cache().verifiedOccurrenceGrammars.getMemorySize() /
                sizeof(DictionaryAttr)};
  }
};
bool isVerifiedSourceSpanGrammar(DictionaryAttr value) {
  return OccurrenceGrammarMemoAccess::containsSpan(value);
}
void rememberVerifiedSourceSpanGrammar(DictionaryAttr value) {
  OccurrenceGrammarMemoAccess::rememberSpan(value);
}
std::pair<uint64_t, uint64_t>
sourceSpanGrammarCacheShape(MLIRContext *context) {
  return OccurrenceGrammarMemoAccess::spanShape(context);
}
bool isVerifiedStaticExpressionGrammar(DictionaryAttr value) {
  return OccurrenceGrammarMemoAccess::containsStatic(value);
}
void rememberVerifiedStaticExpressionGrammar(DictionaryAttr value) {
  OccurrenceGrammarMemoAccess::rememberStatic(value);
}
std::pair<uint64_t, uint64_t>
staticExpressionGrammarCacheShape(MLIRContext *context) {
  return OccurrenceGrammarMemoAccess::staticShape(context);
}
bool isVerifiedOccurrenceGrammar(DictionaryAttr value) {
  return OccurrenceGrammarMemoAccess::contains(value);
}
std::pair<uint64_t, uint64_t>
occurrenceGrammarCacheShape(MLIRContext *context) {
  return OccurrenceGrammarMemoAccess::shape(context);
}
namespace {

LogicalResult requireExactFields(DictionaryAttr value, size_t count,
                                 StringRef recordName, EmitError emitError) {
  if (!value || value.size() != count)
    return emitError() << recordName << " must contain exactly " << count
                       << " fields";
  return success();
}

LogicalResult verifyDictionaryField(
    DictionaryAttr owner, StringRef field, StringRef ownerName,
    LogicalResult (*verifier)(DictionaryAttr, EmitError), EmitError emitError) {
  auto nested = owner.getAs<DictionaryAttr>(field);
  if (!nested)
    return emitError() << ownerName << " field '" << field
                       << "' must be a DictionaryAttr";
  if (failed(verifier(nested, emitError))) {
    emitError() << ownerName << " field '" << field << "' is invalid";
    return failure();
  }
  return success();
}

LogicalResult verifyOccurrenceArray(ArrayAttr values, StringRef description,
                                    EmitError emitError) {
  if (!values)
    return emitError() << description << " must be an ArrayAttr";
  for (auto [index, value] : llvm::enumerate(values)) {
    auto occurrence = dyn_cast<DictionaryAttr>(value);
    if (!occurrence)
      return emitError() << description << '[' << index
                         << "] must be an Occurrence DictionaryAttr";
    if (failed(verifyOccurrence(occurrence, emitError))) {
      emitError() << description << '[' << index << "] is invalid";
      return failure();
    }
  }
  return success();
}

LogicalResult verifyU64Array(ArrayAttr values, StringRef description,
                             EmitError emitError) {
  if (!values)
    return emitError() << description << " must be an ArrayAttr";
  for (auto [index, value] : llvm::enumerate(values))
    if (failed(decodeU64(dyn_cast<IntegerAttr>(value),
                         (Twine(description) + "[" + Twine(index) + "]").str(),
                         emitError)))
      return failure();
  return success();
}

LogicalResult verifyStaticValueArray(ArrayAttr values, StringRef description,
                                     EmitError emitError) {
  if (!values)
    return emitError() << description << " must be an ArrayAttr";
  for (auto [index, value] : llvm::enumerate(values)) {
    auto staticValue = dyn_cast<DictionaryAttr>(value);
    if (!staticValue)
      return emitError() << description << '[' << index
                         << "] must be a StaticValue DictionaryAttr";
    if (failed(verifyStaticValueStructure(staticValue, emitError))) {
      emitError() << description << '[' << index << "] is invalid";
      return failure();
    }
  }
  return success();
}

bool hasNul(StringRef value) { return value.find('\0') != StringRef::npos; }

LogicalResult verifyRelativePythonPath(StringRef path, EmitError emitError) {
  using llvm::sys::path::Style;
  if (path.empty() || llvm::sys::path::is_absolute(path, Style::posix) ||
      llvm::sys::path::has_root_name(path, Style::windows_slash) ||
      llvm::sys::path::has_root_name(path, Style::windows_backslash) ||
      path.contains('\\') || hasNul(path) || !path.ends_with(".py"))
    return emitError() << "SourceOwner path must be a relative POSIX .py path";
  SmallVector<StringRef> components;
  path.split(components, '/', /*MaxSplit=*/-1, /*KeepEmpty=*/true);
  for (StringRef component : components)
    if (component.empty() || component == "." || component == "..")
      return emitError()
             << "SourceOwner path contains an invalid POSIX component";
  return success();
}

LogicalResult verifyFormalOrdinal(Attribute value, EmitError emitError) {
  if (isa<UnitAttr>(value))
    return success();
  return succeeded(decodeU64(dyn_cast<IntegerAttr>(value),
                             "formal StateRef ordinal", emitError))
             ? success()
             : failure();
}

} // namespace

int compareClosedSourceStructure(Attribute left, Attribute right) {
  if (left == right)
    return 0;
  auto rank = [](Attribute value) -> unsigned {
    if (isa<UnitAttr>(value))
      return 0;
    if (isa<BoolAttr>(value))
      return 1;
    if (isa<IntegerAttr>(value))
      return 2;
    if (isa<MathIntAttr>(value))
      return 3;
    if (isa<StringAttr>(value))
      return 4;
    if (isa<FlatSymbolRefAttr>(value))
      return 5;
    if (isa<ArrayAttr>(value))
      return 6;
    if (isa<DictionaryAttr>(value))
      return 7;
    llvm_unreachable(
        "closed source structural order requires verified identity attributes");
  };
  unsigned leftRank = rank(left);
  unsigned rightRank = rank(right);
  if (leftRank != rightRank)
    return leftRank < rightRank ? -1 : 1;
  if (isa<UnitAttr>(left))
    return 0;
  if (auto lhs = dyn_cast<BoolAttr>(left)) {
    bool rhs = cast<BoolAttr>(right).getValue();
    return lhs.getValue() == rhs ? 0 : lhs.getValue() ? 1 : -1;
  }
  if (auto lhs = dyn_cast<IntegerAttr>(left)) {
    llvm::APSInt a(lhs.getValue(), /*isUnsigned=*/true);
    llvm::APSInt b(cast<IntegerAttr>(right).getValue(), /*isUnsigned=*/true);
    return llvm::APSInt::compareValues(a, b);
  }
  if (auto lhs = dyn_cast<MathIntAttr>(left))
    return llvm::APSInt::compareValues(
        llvm::APSInt(lhs.getCanonicalValue()),
        llvm::APSInt(cast<MathIntAttr>(right).getCanonicalValue()));
  if (auto lhs = dyn_cast<StringAttr>(left))
    return lhs.getValue().compare(cast<StringAttr>(right).getValue());
  if (auto lhs = dyn_cast<FlatSymbolRefAttr>(left))
    return lhs.getValue().compare(cast<FlatSymbolRefAttr>(right).getValue());
  if (auto lhs = dyn_cast<ArrayAttr>(left)) {
    auto rhs = cast<ArrayAttr>(right);
    for (size_t index = 0; index < std::min(lhs.size(), rhs.size()); ++index) {
      int part = compareClosedSourceStructure(lhs[index], rhs[index]);
      if (part)
        return part;
    }
    return lhs.size() == rhs.size() ? 0 : lhs.size() < rhs.size() ? -1 : 1;
  }
  auto lhs = cast<DictionaryAttr>(left);
  auto rhs = cast<DictionaryAttr>(right);
  auto lit = lhs.begin();
  auto rit = rhs.begin();
  while (lit != lhs.end() && rit != rhs.end()) {
    int key = lit->getName().getValue().compare(rit->getName().getValue());
    if (key)
      return key;
    int value = compareClosedSourceStructure(lit->getValue(), rit->getValue());
    if (value)
      return value;
    ++lit;
    ++rit;
  }
  return lit == lhs.end() && rit == rhs.end() ? 0 : lit == lhs.end() ? -1 : 1;
}

LogicalResult verifySourceOwner(DictionaryAttr value, EmitError emitError) {
  if (failed(requireExactFields(value, 2, "SourceOwner", emitError)))
    return failure();
  auto package = value.getAs<StringAttr>("package");
  auto path = value.getAs<StringAttr>("path");
  if (!package)
    return emitError() << "SourceOwner package must be a StringAttr";
  if (!path)
    return emitError() << "SourceOwner path must be a StringAttr";
  return verifyRelativePythonPath(path.getValue(), emitError);
}

LogicalResult verifyExpansionFrame(DictionaryAttr value, EmitError emitError) {
  if (!value)
    return emitError() << "ExpansionFrame must be a DictionaryAttr";
  auto kind = value.getAs<StringAttr>("kind");
  if (!kind)
    return emitError() << "ExpansionFrame kind must be a StringAttr";
  if (kind.getValue() == "call") {
    if (failed(requireExactFields(value, 3, "call ExpansionFrame", emitError)))
      return failure();
    if (failed(verifyDictionaryField(value, "site", "call ExpansionFrame",
                                     verifySite, emitError)))
      return failure();
    if (!value.getAs<FlatSymbolRefAttr>("callee"))
      return emitError()
             << "call ExpansionFrame callee must be a FlatSymbolRefAttr";
    return success();
  }
  if (kind.getValue() == "iteration") {
    if (failed(requireExactFields(value, 4, "iteration ExpansionFrame",
                                  emitError)))
      return failure();
    if (failed(verifyDictionaryField(value, "site", "iteration ExpansionFrame",
                                     verifySite, emitError)))
      return failure();
    if (failed(decodeU64(value.getAs<IntegerAttr>("ordinal"),
                         "iteration ExpansionFrame ordinal", emitError)))
      return failure();
    return verifyDictionaryField(value, "value", "iteration ExpansionFrame",
                                 verifyStaticValueStructure, emitError);
  }
  return emitError() << "ExpansionFrame kind must be 'call' or 'iteration'";
}

LogicalResult verifyOccurrence(DictionaryAttr value, EmitError emitError) {
  if (isVerifiedOccurrenceGrammar(value))
    return success();
  if (failed(requireExactFields(value, 2, "Occurrence", emitError)))
    return failure();
  if (failed(verifyDictionaryField(value, "site", "Occurrence", verifySite,
                                   emitError)))
    return failure();
  auto expansion = value.getAs<ArrayAttr>("expansion");
  if (!expansion)
    return emitError() << "Occurrence expansion must be an ArrayAttr";
  for (auto [index, frame] : llvm::enumerate(expansion)) {
    auto record = dyn_cast<DictionaryAttr>(frame);
    if (!record)
      return emitError() << "Occurrence expansion[" << index
                         << "] must be an ExpansionFrame DictionaryAttr";
    if (failed(verifyExpansionFrame(record, emitError))) {
      emitError() << "Occurrence expansion[" << index << "] is invalid";
      return failure();
    }
  }
  OccurrenceGrammarMemoAccess::remember(value);
  return success();
}

LogicalResult verifySpecKey(DictionaryAttr value, EmitError emitError) {
  if (failed(requireExactFields(value, 2, "SpecKey", emitError)))
    return failure();
  if (!value.getAs<FlatSymbolRefAttr>("definition"))
    return emitError() << "SpecKey definition must be a FlatSymbolRefAttr";
  return verifyStaticValueArray(value.getAs<ArrayAttr>("arguments"),
                                "SpecKey arguments", emitError);
}

LogicalResult verifyValueID(DictionaryAttr value, EmitError emitError) {
  if (failed(requireExactFields(value, 2, "ValueID", emitError)))
    return failure();
  if (failed(verifyDictionaryField(value, "origin", "ValueID", verifyOccurrence,
                                   emitError)))
    return failure();
  return succeeded(decodeU32(value.getAs<IntegerAttr>("slot"), "ValueID slot",
                             emitError))
             ? success()
             : failure();
}

LogicalResult verifyUseID(DictionaryAttr value, EmitError emitError) {
  if (failed(requireExactFields(value, 3, "UseID", emitError)))
    return failure();
  if (failed(verifyDictionaryField(value, "origin", "UseID", verifyOccurrence,
                                   emitError)))
    return failure();
  auto role = value.getAs<StringAttr>("role");
  if (!role ||
      (role.getValue() != "next" && role.getValue() != "helper_return"))
    return emitError() << "UseID role must be 'next' or 'helper_return'";
  return succeeded(decodeU32(value.getAs<IntegerAttr>("slot"), "UseID slot",
                             emitError))
             ? success()
             : failure();
}

LogicalResult verifyCheckID(DictionaryAttr value, EmitError emitError) {
  if (failed(requireExactFields(value, 3, "CheckID", emitError)))
    return failure();
  if (failed(verifyDictionaryField(value, "registration", "CheckID",
                                   verifyOccurrence, emitError)) ||
      failed(verifyDictionaryField(value, "check", "CheckID", verifyOccurrence,
                                   emitError)))
    return failure();
  return succeeded(decodeU64(value.getAs<IntegerAttr>("obligation"),
                             "CheckID obligation", emitError))
             ? success()
             : failure();
}

LogicalResult verifyFlattenedObservationPath(ArrayAttr path,
                                             EmitError emitError) {
  if (!path || path.empty() || path.size() > 256)
    return emitError() << "flattened observation owner requires a nonempty instance path";
  for (Attribute component : path) {
    auto name = dyn_cast<StringAttr>(component);
    if (!name || name.getValue().empty() || name.getValue().contains('/') ||
        name.getValue().contains('\0'))
      return emitError() << "invalid flattened observation owner path component";
  }
  return success();
}

LogicalResult verifyObservationID(DictionaryAttr value, EmitError emitError) {
  Attribute flattenedPath = value ? value.get("flattened_owner") : Attribute();
  if (failed(requireExactFields(value, flattenedPath ? 6 : 5,
                                "ObservationID", emitError)) ||
      failed(verifyDictionaryField(value, "registration", "ObservationID",
                                   verifyOccurrence, emitError)) ||
      failed(verifyDictionaryField(value, "site", "ObservationID",
                                   verifyOccurrence, emitError)) ||
      failed(verifyDictionaryField(value, "owner", "ObservationID",
                                   verifyOwnerRef, emitError)))
    return failure();
  auto ordinal = value.getAs<IntegerAttr>("ordinal");
  auto type =
      ordinal ? dyn_cast<IntegerType>(ordinal.getType()) : IntegerType();
  if (!type || !type.isSignless() || type.getWidth() != 64 ||
      ordinal.getInt() < 0)
    return emitError()
           << "ObservationID ordinal must be a nonnegative signless i64";
  auto invocation = value.getAs<ArrayAttr>("invocation");
  if (!invocation)
    return emitError() << "ObservationID invocation must be an ArrayAttr";
  for (auto raw : invocation) {
    auto frame = dyn_cast<DictionaryAttr>(raw);
    if (failed(requireExactFields(frame, 2, "observation invocation",
                                  emitError)) ||
        failed(verifyDictionaryField(frame, "call", "observation invocation",
                                     verifyOccurrence, emitError)) ||
        failed(verifyDictionaryField(frame, "receiver",
                                     "observation invocation", verifyOwnerRef,
                                     emitError)))
      return failure();
  }
  auto owner = value.getAs<DictionaryAttr>("owner");
  if (flattenedPath) {
    if (!invocation.empty())
      return emitError() << "flattened observation owner requires local physical routing";
    if (failed(verifyFlattenedObservationPath(dyn_cast<ArrayAttr>(flattenedPath),
                                              emitError)))
      return failure();
  }
  if (invocation.empty()) {
    if (!owner.getAs<ArrayAttr>("instance_path").empty())
      return emitError() << "empty observation invocation requires self owner";
  } else if (cast<DictionaryAttr>(invocation[invocation.size() - 1])
                 .getAs<DictionaryAttr>("receiver") != owner) {
    return emitError() << "observation owner must equal final receiver";
  }
  return success();
}

LogicalResult verifyProofScope(DictionaryAttr value, EmitError emitError) {
  if (failed(requireExactFields(value, 2, "ProofScope", emitError)))
    return failure();
  if (failed(verifyDictionaryField(value, "specialization", "ProofScope",
                                   verifySpecKey, emitError)) ||
      failed(verifyDictionaryField(value, "registration", "ProofScope",
                                   verifyOccurrence, emitError)))
    return failure();
  return success();
}

LogicalResult verifyOwnerRef(DictionaryAttr value, EmitError emitError) {
  if (failed(requireExactFields(value, 1, "OwnerRef", emitError)))
    return failure();
  return verifyOccurrenceArray(value.getAs<ArrayAttr>("instance_path"),
                               "OwnerRef instance_path", emitError);
}

LogicalResult verifyStateID(DictionaryAttr value, EmitError emitError) {
  if (failed(requireExactFields(value, 3, "StateID", emitError)))
    return failure();
  if (failed(verifyDictionaryField(value, "owner", "StateID", verifyOwnerRef,
                                   emitError)) ||
      failed(verifyDictionaryField(value, "declaration", "StateID",
                                   verifyOccurrence, emitError)))
    return failure();
  return verifyU64Array(value.getAs<ArrayAttr>("element"), "StateID element",
                        emitError);
}

LogicalResult verifyStateRef(DictionaryAttr value, EmitError emitError) {
  if (!value)
    return emitError() << "StateRef must be a DictionaryAttr";
  auto kind = value.getAs<StringAttr>("kind");
  if (!kind)
    return emitError() << "StateRef kind must be a StringAttr";
  if (kind.getValue() == "owned") {
    if (failed(requireExactFields(value, 3, "owned StateRef", emitError)))
      return failure();
    if (failed(verifyDictionaryField(value, "declaration", "owned StateRef",
                                     verifyOccurrence, emitError)))
      return failure();
    return verifyU64Array(value.getAs<ArrayAttr>("element"),
                          "owned StateRef element", emitError);
  }
  if (kind.getValue() == "formal") {
    if (failed(requireExactFields(value, 3, "formal StateRef", emitError)))
      return failure();
    if (!value.getAs<StringAttr>("parameter"))
      return emitError() << "formal StateRef parameter must be a StringAttr";
    return verifyFormalOrdinal(value.get("ordinal"), emitError);
  }
  return emitError() << "StateRef kind must be 'owned' or 'formal'";
}

LogicalResult verifyOriginDefinition(DictionaryAttr origin,
                                     FlatSymbolRefAttr expected,
                                     StringRef description,
                                     EmitError emitError) {
  auto site = origin ? origin.getAs<DictionaryAttr>("site") : DictionaryAttr();
  auto definition =
      site ? site.getAs<FlatSymbolRefAttr>("definition") : FlatSymbolRefAttr();
  if (!expected || !definition || definition != expected)
    return emitError()
           << description
           << " occurrence definition does not match its canonical symbol";
  return success();
}
} // namespace acir::ac::detail
