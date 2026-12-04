#ifndef PYCIRCUIT_LIB_DIALECT_ACIR_SOURCEPROVENANCE_H
#define PYCIRCUIT_LIB_DIALECT_ACIR_SOURCEPROVENANCE_H

#include "Dialect/ACIR/ACIRSourceContracts.h"
#include "mlir/IR/Builders.h"
#include "llvm/ADT/MapVector.h"
#include "llvm/ADT/STLExtras.h"

#include <limits>
#include <utility>

namespace acir::ac::detail {

inline constexpr llvm::StringLiteral sourceSitesAttr = "ac.source_sites";

struct AuthoredSite {
  mlir::StringAttr operation;
  mlir::DictionaryAttr occurrence;
  mlir::LocationAttr location;
  mlir::StringAttr anchor;
};

inline mlir::LocationAttr decodeAuthoredLocation(mlir::StringAttr path,
                                                 mlir::Attribute raw) {
  auto coordinates = mlir::dyn_cast<mlir::DenseI64ArrayAttr>(raw);
  if (!coordinates)
    return mlir::dyn_cast<mlir::LocationAttr>(raw);
  auto values = coordinates.asArrayRef();
  if ((values.size() != 2 && values.size() != 4) ||
      llvm::any_of(values, [](int64_t number) {
        return number < 1 || number > std::numeric_limits<unsigned>::max();
      }))
    return {};
  if (values.size() == 2 || (values[0] == values[2] && values[1] == values[3]))
    return mlir::FileLineColLoc::get(path, values[0], values[1]);
  if (std::pair(values[2], values[3]) < std::pair(values[0], values[1]))
    return {};
  if (values[0] == values[2])
    return mlir::FileLineColRange::get(path, values[0], values[1], values[3]);
  return mlir::FileLineColRange::get(path, values[0], values[1], values[2], values[3]);
}

struct AuthoredSiteReference {
  mlir::LocationAttr location;
  mlir::FlatSymbolRefAttr definition;
  mlir::StringAttr anchor;
};

inline AuthoredSiteReference lookupAuthoredSite(
    mlir::ArrayAttr records, mlir::DenseI32ArrayAttr reference,
    mlir::StringRef expectedOperation) {
  if (!records || !reference || reference.size() != 3)
    return {};
  auto at = [](mlir::ArrayAttr rows, int32_t offset) -> mlir::ArrayAttr {
    if (!rows || offset < 0 || size_t(offset) >= rows.size())
      return {};
    return mlir::dyn_cast<mlir::ArrayAttr>(rows[offset]);
  };
  auto record = at(records, reference[0]);
  if (!record || record.size() != 3)
    return {};
  auto owner = mlir::dyn_cast<mlir::DictionaryAttr>(record[0]);
  auto group = at(mlir::dyn_cast<mlir::ArrayAttr>(record[1]), reference[1]);
  if (!owner || !group || group.size() != 3)
    return {};
  auto path = owner.getAs<mlir::StringAttr>("path");
  auto row = at(mlir::dyn_cast<mlir::ArrayAttr>(group[2]), reference[2]);
  if (!path || !row || row.size() < 3)
    return {};
  auto operation = mlir::dyn_cast<mlir::StringAttr>(row[0]);
  if (!operation || operation.getValue() != expectedOperation)
    return {};
  auto definition = mlir::dyn_cast<mlir::FlatSymbolRefAttr>(group[0]);
  if (!definition)
    return {};
  return {decodeAuthoredLocation(path, row[2]), definition,
          row.size() > 3 ? mlir::dyn_cast<mlir::StringAttr>(row[3]) : mlir::StringAttr()};
}

inline mlir::LocationAttr lookupAuthoredSiteLocation(
    mlir::ArrayAttr records, mlir::DenseI32ArrayAttr reference,
    mlir::StringRef expectedOperation) {
  return lookupAuthoredSite(records, reference, expectedOperation).location;
}

inline mlir::DictionaryAttr authoredSiteSpan(mlir::LocationAttr source) {
  auto range = mlir::dyn_cast_if_present<mlir::FileLineColRange>(source);
  if (!range)
    return {};
  mlir::Builder b(range.getContext());
  uint64_t line = range.getStartLine(), column = range.getStartColumn();
  uint64_t endLine = range.getEndLine(), endColumn = range.getEndColumn();
  if (std::pair(endLine, endColumn) <= std::pair(line, column)) {
    endLine = line;
    endColumn = column + 1;
  }
  return b.getDictionaryAttr({
      b.getNamedAttr("path", range.getFilename()),
      b.getNamedAttr("line", b.getI64IntegerAttr(line)),
      b.getNamedAttr("column", b.getI64IntegerAttr(column)),
      b.getNamedAttr("end_line", b.getI64IntegerAttr(endLine)),
      b.getNamedAttr("end_column", b.getI64IntegerAttr(endColumn))});
}

// A file owns one table. Each definition stores its common AST path prefix;
// each row stores the remainder and the line/column relative to that file.
inline mlir::ArrayAttr encodeAuthoredSites(mlir::DictionaryAttr owner,
                                          llvm::ArrayRef<AuthoredSite> sites) {
  mlir::Builder b(owner.getContext());
  llvm::MapVector<mlir::Attribute, llvm::SmallVector<const AuthoredSite *>>
      byDefinition;
  auto getSite = [](const AuthoredSite &site) {
    return site.occurrence.getAs<mlir::DictionaryAttr>("site");
  };
  auto getPath = [&](const AuthoredSite &site) {
    return getSite(site).getAs<mlir::ArrayAttr>("ast_path").getValue();
  };
  auto compactPath = [&](llvm::ArrayRef<mlir::Attribute> path) {
    llvm::SmallVector<mlir::Attribute> components;
    for (auto raw : path) {
      auto component = mlir::cast<mlir::DictionaryAttr>(raw);
      auto kind = component.getAs<mlir::StringAttr>("kind").getValue();
      components.push_back(component.get(kind == "field" ? "name" : "value"));
    }
    return b.getArrayAttr(components);
  };
  for (const AuthoredSite &site : sites)
    byDefinition[getSite(site).get("definition")].push_back(&site);

  llvm::SmallVector<mlir::Attribute> definitions;
  auto file = owner.getAs<mlir::StringAttr>("path");
  for (auto &[definition, entries] : byDefinition) {
    auto prefix = getPath(*entries.front());
    for (const auto *entry : entries) {
      auto path = getPath(*entry);
      size_t length = 0;
      while (length < std::min(prefix.size(), path.size()) &&
             prefix[length] == path[length])
        ++length;
      prefix = prefix.take_front(length);
    }
    llvm::SmallVector<mlir::Attribute> rows;
    for (const auto *entry : entries) {
      mlir::Attribute where = entry->location;
      if (auto range = mlir::dyn_cast<mlir::FileLineColRange>(where);
          range && range.getFilename() == file) {
        auto start = std::pair(range.getStartLine(), range.getStartColumn());
        auto end = std::pair(range.getEndLine(), range.getEndColumn());
        if (start < end)
          where = b.getDenseI64ArrayAttr({start.first, start.second,
                                          end.first, end.second});
        else
          where = b.getDenseI64ArrayAttr({start.first, start.second});
      }
      llvm::SmallVector<mlir::Attribute> row = {
          entry->operation, compactPath(getPath(*entry).drop_front(prefix.size())),
          where};
      if (entry->anchor)
        row.push_back(entry->anchor);
      if (auto expansion = entry->occurrence.getAs<mlir::ArrayAttr>("expansion");
          expansion && !expansion.empty())
        row.push_back(expansion);
      rows.push_back(b.getArrayAttr(row));
    }
    definitions.push_back(
        b.getArrayAttr({definition, compactPath(prefix), b.getArrayAttr(rows)}));
  }
  return b.getArrayAttr(definitions);
}

inline mlir::LogicalResult readAuthoredSites(
    mlir::DictionaryAttr owner, mlir::ArrayAttr groups,
    llvm::function_ref<mlir::LogicalResult(AuthoredSite)> visit,
    EmitError emitError) {
  mlir::Builder b(owner.getContext());
  auto path = owner.getAs<mlir::StringAttr>("path");
  if (!path)
    return emitError() << "source provenance requires a SourceOwner path";
  auto appendPath = [&](mlir::ArrayAttr components,
                        llvm::SmallVectorImpl<mlir::Attribute> &into) {
    for (auto raw : components) {
      mlir::StringRef kind = mlir::isa<mlir::StringAttr>(raw) ? "field" : "index";
      into.push_back(b.getDictionaryAttr({
          b.getNamedAttr("kind", b.getStringAttr(kind)),
          b.getNamedAttr(kind == "field" ? "name" : "value", raw)}));
    }
  };
  for (auto raw : groups) {
    auto group = mlir::dyn_cast<mlir::ArrayAttr>(raw);
    if (!group || group.size() != 3 ||
        !mlir::isa<mlir::FlatSymbolRefAttr>(group[0]) ||
        !mlir::isa<mlir::ArrayAttr>(group[1]) ||
        !mlir::isa<mlir::ArrayAttr>(group[2]))
      return emitError() << "invalid source provenance definition";
    llvm::SmallVector<mlir::Attribute> prefix;
    appendPath(mlir::cast<mlir::ArrayAttr>(group[1]), prefix);
    for (auto rawRow : mlir::cast<mlir::ArrayAttr>(group[2])) {
      auto row = mlir::dyn_cast<mlir::ArrayAttr>(rawRow);
      if (!row || row.size() < 3 || row.size() > 5 ||
          !mlir::isa<mlir::StringAttr>(row[0]) ||
          !mlir::isa<mlir::ArrayAttr>(row[1]))
        return emitError() << "invalid source provenance row";
      auto operation = mlir::cast<mlir::StringAttr>(row[0]);
      auto where = decodeAuthoredLocation(path, row[2]);
      if (!where)
        return emitError() << "invalid source provenance location";
      llvm::SmallVector<mlir::Attribute> components(prefix);
      appendPath(mlir::cast<mlir::ArrayAttr>(row[1]), components);
      auto placement = operation.getValue() == "ac.instance";
      auto control = operation.getValue() == "ac.control";
      unsigned next = 3;
      mlir::StringAttr anchor;
      if ((placement || control || operation.getValue() == "ac.rule") &&
          next < row.size())
        if ((anchor = mlir::dyn_cast<mlir::StringAttr>(row[next])))
          ++next;
      if (placement && !anchor)
        return emitError() << "source provenance placement has no identity";
      if (control && !anchor)
        return emitError() << "source control provenance has no Rule anchor";
      auto expansion = b.getArrayAttr({});
      if (next < row.size())
        expansion = mlir::dyn_cast<mlir::ArrayAttr>(row[next++]);
      if (!expansion || next != row.size())
        return emitError() << "invalid source provenance expansion";
      auto occurrence = b.getDictionaryAttr({
          b.getNamedAttr("expansion", expansion),
          b.getNamedAttr("site", b.getDictionaryAttr({
              b.getNamedAttr("definition", group[0]),
              b.getNamedAttr("ast_path", b.getArrayAttr(components))}))});
      if (mlir::failed(verifyOccurrence(occurrence, emitError)) ||
          mlir::failed(visit({operation, occurrence, where, anchor})))
        return mlir::failure();
    }
  }
  return mlir::success();
}

} // namespace acir::ac::detail

#endif
