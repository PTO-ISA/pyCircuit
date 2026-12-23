#include "Target/Common/Metadata.h"

#include "pycircuit/Dialect/ACIR/ACIRDialect.h"

using namespace mlir;

namespace acir::target {

FailureOr<llvm::json::Value>
emissionMetadataValue(Attribute value, Operation *site) {
  if (auto item = dyn_cast<StringAttr>(value))
    return llvm::json::Value(item.getValue());
  if (auto item = dyn_cast<FlatSymbolRefAttr>(value))
    return llvm::json::Value(item.getValue());
  if (auto item = dyn_cast<BoolAttr>(value))
    return llvm::json::Value(item.getValue());
  if (auto item = dyn_cast<IntegerAttr>(value)) {
    if (item.getValue().getActiveBits() > 64)
      return site->emitOpError() << "emission metadata integer exceeds u64";
    return llvm::json::Value(item.getValue().getZExtValue());
  }
  if (auto item = dyn_cast<acir::ac::MathIntAttr>(value))
    return llvm::json::Value(item.getCanonicalValue());
  if (auto items = dyn_cast<ArrayAttr>(value)) {
    llvm::json::Array result;
    for (Attribute item : items) {
      auto converted = emissionMetadataValue(item, site);
      if (failed(converted))
        return failure();
      result.push_back(std::move(*converted));
    }
    return llvm::json::Value(std::move(result));
  }
  if (auto items = dyn_cast<DictionaryAttr>(value)) {
    llvm::json::Object result;
    for (const NamedAttribute &item : items) {
      auto converted = emissionMetadataValue(item.getValue(), site);
      if (failed(converted))
        return failure();
      result[item.getName().str()] = std::move(*converted);
    }
    return llvm::json::Value(std::move(result));
  }
  return site->emitOpError() << "unsupported emission metadata attribute";
}

namespace {

// The array at `offset` of a row, or none when the row or the index is
// missing.
ArrayAttr rowAt(ArrayAttr rows, int32_t offset) {
  if (!rows || offset < 0 || static_cast<size_t>(offset) >= rows.size())
    return {};
  return dyn_cast<ArrayAttr>(rows[static_cast<size_t>(offset)]);
}

} // namespace

FailureOr<std::string> emissionMetadataJson(Attribute value, Operation *site) {
  auto converted = emissionMetadataValue(value, site);
  if (failed(converted))
    return failure();
  std::string text;
  llvm::raw_string_ostream out(text);
  out << *converted;
  return text;
}

FailureOr<SourceSite> resolveSourceSite(ArrayAttr sourceSites,
                                        llvm::ArrayRef<int32_t> index,
                                        llvm::StringRef *refusal, bool assertion) {
  // The provenance table nests three levels: the source, its definitions and
  // the rows of one definition. An effect records which row it came from.
  const bool indexed = index.size() == 3;
  const int32_t none = -1;
  ArrayAttr record = rowAt(sourceSites, indexed ? index[0] : none);
  ArrayAttr groups = rowAt(record, 1);
  ArrayAttr group = rowAt(groups, indexed ? index[1] : none);
  ArrayAttr rows = group && group.size() >= 3
                       ? dyn_cast<ArrayAttr>(group[2])
                       : nullptr;
  ArrayAttr row = rowAt(rows, indexed ? index[2] : none);
  // A site row is [operation, path, span]. Four or five elements mean an
  // anchor or an expansion, and another operation is not an observation.
  auto operation =
      row && !row.empty() ? dyn_cast<StringAttr>(row[0]) : nullptr;
  if (!operation || operation.getValue() != (assertion ? "ac.expect" : "ac.observe") ||
      row.size() != 3) {
    *refusal = assertion ? "expected a plain ac.expect source site"
                         : "a source_site that is not a plain ac.observe row";
    return failure();
  }
  auto owner =
      record && !record.empty() ? dyn_cast<DictionaryAttr>(record[0]) : nullptr;
  auto package = owner ? owner.getAs<StringAttr>("package") : nullptr;
  auto path = owner ? owner.getAs<StringAttr>("path") : nullptr;
  auto definition =
      group && !group.empty() ? dyn_cast<FlatSymbolRefAttr>(group[0]) : nullptr;
  auto authored = dyn_cast<ArrayAttr>(row[1]);
  auto span = dyn_cast<DenseI64ArrayAttr>(row[2]);
  if (!package || !path || !definition || !authored || !span) {
    *refusal = "an observation without a resolvable source site";
    return failure();
  }

  SourceSite resolved;
  resolved.source = {package.getValue().str(), path.getValue().str()};
  resolved.definition = definition.getValue().str();
  for (Attribute component : authored) {
    if (auto field = dyn_cast<StringAttr>(component)) {
      resolved.path.emplace_back(field.getValue().str());
      continue;
    }
    // A path index is written as a JSON number from its unsigned bits. A
    // negative value would be published as a huge number, so it is diagnosed
    // here.
    auto number = dyn_cast<IntegerAttr>(component);
    auto type = number ? dyn_cast<IntegerType>(number.getType()) : nullptr;
    if (!type || (!type.isUnsigned() && number.getValue().isNegative()) ||
        number.getValue().getActiveBits() > 64) {
      *refusal = "an observation whose source path holds a component that "
                 "is not a string or a non-negative index";
      return failure();
    }
    resolved.path.emplace_back(number.getValue().getZExtValue());
  }
  auto coordinates = span.asArrayRef();
  if (coordinates.size() != 4) {
    *refusal =
        "an observation whose source span does not hold four coordinates";
    return failure();
  }
  for (auto [position, coordinate] : llvm::enumerate(coordinates)) {
    if (coordinate < 0) {
      *refusal = "an observation whose source span holds a negative "
                 "coordinate";
      return failure();
    }
    resolved.span[position] = static_cast<std::uint64_t>(coordinate);
  }
  return resolved;
}

llvm::json::Object sourceSiteJson(const SourceSite &site) {
  llvm::json::Array path;
  for (const auto &component : site.path) {
    if (auto field = std::get_if<std::string>(&component))
      path.emplace_back(*field);
    else
      path.emplace_back(std::get<std::uint64_t>(component));
  }
  llvm::json::Object json;
  json["definition"] = site.definition;
  json["path"] = std::move(path);
  llvm::json::Array span;
  for (std::uint64_t coordinate : site.span)
    span.emplace_back(static_cast<std::int64_t>(coordinate));
  json["span"] = std::move(span);
  json["source"] = llvm::json::Object{{"package", site.source.package},
                                      {"path", site.source.path}};
  return json;
}

} // namespace acir::target
