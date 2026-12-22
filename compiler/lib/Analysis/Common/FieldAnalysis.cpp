// SPDX-License-Identifier: BSD-3-Clause
#include "pycircuit/Analysis/Common/FieldAnalysis.h"
#include "Dialect/ACIR/SourceCheckBudget.h"
#include "pycircuit/Dialect/ACIR/ACIRTypes.h"
#include "llvm/ADT/ScopeExit.h"
#include <algorithm>
#include <limits>

using namespace mlir;

namespace acir::analysis {
namespace {
using Budget = ac::detail::SourceCheckBudget;

LogicalResult charge(const FieldDebit &debit, Operation *site, uint64_t work) {
  return debit ? debit(work, site) : success();
}

// Pay for an insertion and any required growth before publishing a new key.
// The result lives off-map, so subsequent growth never moves borrowed data.
template <typename Map>
LogicalResult insertCost(const Map &map, uint64_t objectSize,
                         const FieldDebit &debit, Operation *site) {
  if (!debit)
    return success();
  using Bucket = typename Map::value_type;
  uint64_t capacity = map.getMemorySize() / sizeof(Bucket);
  uint64_t work = Budget::add(4, Budget::bytes(objectSize));
  if ((map.size() + 1) * 4 >= capacity * 3) {
    uint64_t extra = capacity ? capacity : 64;
    work = Budget::add(work, Budget::add(capacity, Budget::bytes(
        Budget::multiply(extra, sizeof(Bucket)))));
  }
  return debit(work, site);
}
} // namespace

const FieldDecl *FieldIndex::Record::find(StringAttr name) const {
  auto found = ordinals.find(name);
  return found == ordinals.end() ? nullptr : &fields[found->second];
}

FailureOr<const FieldIndex::Record *>
FieldIndex::get(Operation *decl, Operation *site, const FieldDebit &debit) {
  if (failed(charge(debit, site, 2)))
    return failure();
  if (!decl)
    return site->emitOpError("unresolved nominal hardware struct");
  if (auto it = records.find(decl); it != records.end())
    return it->second.get();
  auto fields = decl->getAttrOfType<ArrayAttr>("fields");
  if (!fields || fields.empty())
    return site->emitOpError("expected a nonempty struct declaration");
  using Entry = decltype(Record::ordinals)::value_type;
  auto cost = Budget::multiply(fields.size(), 2 + Budget::bytes(
      sizeof(FieldDecl) + 2 * sizeof(Entry)));
  if (failed(charge(debit, site, cost)) ||
      failed(insertCost(records, sizeof(Record), debit, site)))
    return failure();
  auto record = std::make_unique<Record>();
  record->fields.reserve(fields.size());
  record->ordinals.reserve(fields.size());
  for (Attribute raw : fields) {
    auto field = dyn_cast<DictionaryAttr>(raw);
    auto name = field ? field.getAs<StringAttr>("name") : StringAttr();
    auto type = field ? field.getAs<TypeAttr>("type") : TypeAttr();
    if (!name || name.getValue().empty() || !type)
      return site->emitOpError("invalid struct field");
    unsigned ordinal = record->fields.size();
    if (!record->ordinals.try_emplace(name, ordinal).second)
      return site->emitOpError("duplicate struct field ") << name;
    record->fields.push_back({name, type.getValue(), ordinal});
  }
  return records.try_emplace(decl, std::move(record)).first->second.get();
}

FailureOr<const FieldDecl *> FieldIndex::lookup(
    Operation *decl, StringAttr name, Operation *site, const FieldDebit &debit) {
  auto record = get(decl, site, debit);
  if (failed(record))
    return failure();
  return (*record)->find(name);
}

FailureOr<const FieldTree *> FieldAnalysis::get(
    Type input, const BindingKey &scope, Operation *site,
    Resolve resolve, const FieldDebit &debit) {
  if (failed(charge(debit, site, 3)))
    return failure();
  auto resolved = resolve(input);
  if (failed(resolved))
    return failure();
  Type type = resolved->canonicalType;
  auto key = std::make_pair(type, scope);
  if (auto it = trees.find(key); it != trees.end()) {
    if (!it->second)
      return site->emitOpError("recursive logical struct layout");
    return it->second.get();
  }
  if (failed(insertCost(trees, sizeof(FieldTree), debit, site)))
    return failure();
  trees.try_emplace(key);
  llvm::scope_exit cleanup([&] { trees.erase(key); });
  auto tree = std::make_unique<FieldTree>();
  tree->type = type;
  if (auto table = dyn_cast<ac::TableType>(type)) {
    auto child = get(table.getElementType(), scope, site, resolve, debit);
    if (failed(child))
      return failure();
    tree->element = &(*child)->structure();
    tree->nodeCount = (*child)->nodeCount;
    tree->leafCount = (*child)->leafCount;
  } else if (isa<ac::StructType>(type)) {
    auto record = declarations.get(resolved->declaration, site, debit);
    if (failed(record))
      return failure();
    tree->record = *record;
    tree->leafCount = 0;
    const auto &fields = tree->record->fields;
    if (failed(charge(debit, site, Budget::multiply(
            fields.size(), 1 + Budget::bytes(sizeof(FieldInfo))))))
      return failure();
    tree->fields.reserve(fields.size());
    for (const auto &field : fields) {
      auto child = get(field.declaredType, scope, site, resolve, debit);
      if (failed(child))
        return failure();
      if ((*child)->nodeCount >
          std::numeric_limits<FieldID>::max() - tree->nodeCount)
        return site->emitOpError("logical field count overflow");
      tree->fields.push_back({tree->nodeCount, (*child)->type, *child});
      tree->nodeCount += (*child)->nodeCount;
      // The node-count check also bounds this sum.
      tree->leafCount += (*child)->leafCount;
    }
  }
  // C1 keeps unbound formal identities and symbolic widths. Both are leaves.
  // Child queries may have rehashed the map since inserting the active key.
  auto &result = trees.find(key)->second;
  result = std::move(tree);
  cleanup.release();
  return result.get();
}

const FieldInfo *FieldTree::find(StringAttr name) const {
  const auto &tree = structure();
  const auto *field = tree.record ? tree.record->find(name) : nullptr;
  return field ? &tree.fields[field->ordinal] : nullptr;
}

FailureOr<FieldRef> FieldTree::lookup(ArrayRef<StringAttr> path, Operation *site,
                                      const FieldDebit &debit) const {
  if (failed(charge(debit, site, Budget::add(1, path.size()))))
    return failure();
  const FieldTree *node = this;
  FieldID id = 0;
  unsigned ordinal = 0;
  for (StringAttr name : path) {
    const auto &tree = node->structure();
    if (!tree.record)
      return site->emitOpError("field path projects a non-struct payload");
    const auto *field = tree.record->find(name);
    if (!field)
      return site->emitOpError("field path names unknown field ") << name;
    ordinal = field->ordinal;
    const FieldInfo &step = tree.fields[ordinal];
    id += step.startID;
    node = step.child;
  }
  return FieldRef{this, node, id, node->nodeCount, node->type, ordinal};
}

FailureOr<FieldRef> FieldTree::locate(FieldID id, ac::FieldPath *path,
                                      Operation *site,
                                      const FieldDebit &debit) const {
  if (id >= nodeCount)
    return site->emitOpError("logical field ID out of range");
  if (failed(charge(debit, site, 1)))
    return failure();
  const FieldTree *node = this;
  unsigned ordinal = 0;
  for (FieldID relative = id; relative;) {
    const auto &tree = node->structure();
    auto fields = tree.getFields();
    if (failed(charge(debit, site, Budget::add(
            Budget::orderedLookupCost(fields.size()), path ? 1 : 0))))
      return failure();
    // The first child starts at 1. Every nonzero ID belongs to exactly one
    // direct child, whose start is the last one not greater than relative.
    auto it = std::upper_bound(fields.begin(), fields.end(), relative,
        [](FieldID key, const FieldInfo &field) { return key < field.startID; });
    --it;
    ordinal = it - fields.begin();
    if (path)
      path->push_back(tree.record->fields[ordinal].name);
    relative -= it->startID;
    node = it->child;
  }
  return FieldRef{this, node, id, node->nodeCount, node->type, ordinal};
}

FailureOr<FieldRef> FieldTree::getField(FieldID id, Operation *site,
                                        const FieldDebit &debit) const {
  return locate(id, nullptr, site, debit);
}

FailureOr<ac::FieldPath> FieldTree::getPath(FieldID id, Operation *site,
                                            const FieldDebit &debit) const {
  ac::FieldPath path;
  if (failed(locate(id, &path, site, debit)))
    return failure();
  return path;
}

FailureOr<const LogicalLeaves *>
FieldTree::getLeaves(Operation *site, const FieldDebit &debit) const {
  if (failed(charge(debit, site, 1)))
    return failure();
  const auto &root = structure();
  if (root.leaves)
    return root.leaves.get();
  if (failed(charge(debit, site, Budget::bytes(sizeof(LogicalLeaves)))))
    return failure();
  auto result = std::make_unique<LogicalLeaves>();
  ac::FieldPath path;
  auto visit = [&](auto &&self, const FieldTree &node, FieldID base)
      -> LogicalResult {
    const auto &tree = node.structure();
    if (!tree.record) {
      uint64_t copy = Budget::add(
          Budget::bytes(sizeof(ac::FieldPath) + sizeof(FieldID)),
          Budget::multiply(2, path.size()));
      if (failed(charge(debit, site, copy)))
        return failure();
      result->paths.push_back(path);
      result->ids.push_back(base);
      return success();
    }
    if (failed(charge(debit, site, tree.fields.size())))
      return failure();
    for (const FieldDecl &field : tree.record->fields) {
      const auto &step = tree.fields[field.ordinal];
      path.push_back(field.name);
      if (failed(self(self, *step.child, base + step.startID)))
        return failure();
      path.pop_back();
    }
    return success();
  };
  if (failed(visit(visit, root, 0)))
    return failure();
  root.leaves = std::move(result);
  return root.leaves.get();
}

} // namespace acir::analysis
