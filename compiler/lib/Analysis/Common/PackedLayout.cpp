// SPDX-License-Identifier: BSD-3-Clause
#include "pycircuit/Analysis/Common/PackedLayout.h"
#include "Dialect/ACIR/ACIRSourceContracts.h"
#include "pycircuit/Dialect/ACIR/ACIRTypes.h"
#include "mlir/IR/Operation.h"
#include "llvm/ADT/APSInt.h"
#include "llvm/ADT/ScopeExit.h"
#include <cassert>
#include <limits>

using namespace mlir;

namespace acir::analysis {

SmallVector<uint64_t> TableShape::coordinates(uint64_t ordinal) const {
  assert(ordinal < elementCount && "table ordinal out of bounds");
  SmallVector<uint64_t> result(dimensions.size());
  for (size_t i = dimensions.size(); i-- > 0;) {
    result[i] = ordinal % dimensions[i];
    ordinal /= dimensions[i];
  }
  return result;
}

std::optional<uint64_t> TableShape::ordinal(ArrayRef<uint64_t> coords) const {
  if (coords.size() != dimensions.size())
    return std::nullopt;
  uint64_t result = 0;
  for (size_t i = 0; i < dimensions.size(); ++i) {
    if (coords[i] >= dimensions[i])
      return std::nullopt;
    // The checked element count bounds every partial product.
    result = result * dimensions[i] + coords[i];
  }
  return result;
}

std::optional<uint64_t> TableLayout::elementLow(uint64_t ordinal) const {
  if (!shape || ordinal >= shape->elementCount)
    return std::nullopt;
  return (shape->elementCount - 1 - ordinal) * element->width;
}

std::optional<uint64_t> TableLayout::elementOrdinal(uint64_t bit) const {
  if (!shape || !element->width || bit / element->width >= shape->elementCount)
    return std::nullopt;
  return shape->elementCount - 1 - bit / element->width;
}

ArrayRef<ac::PackedLeaf> PackedLayout::getLeaves() const {
  if (leaves)
    return *leaves;
  auto result = std::make_unique<SmallVector<ac::PackedLeaf>>();
  ac::FieldPath path;
  auto visit = [&](auto &&self, const PackedLayout &layout, uint64_t low) -> void {
    // A table is one physical leaf even when the element is a struct.
    if (!isa<ac::StructType>(layout.type)) {
      result->push_back({path, layout.type, low, layout.width});
      return;
    }
    for (const auto &field : layout.fields) {
      path.push_back(field.name);
      self(self, *field.layout, low + field.low);
      path.pop_back();
    }
  };
  visit(visit, *this, 0);
  leaves = std::move(result);
  return *leaves;
}

FailureOr<const TableShape *> PackedLayoutAnalysis::getShape(
    ArrayAttr shape, const BindingKey &scope, Operation *site, Evaluate evaluate) {
  auto error = [&] { return site->emitOpError(); };
  if (!shape || shape.empty())
    return error() << "table shape requires positive rank";
  auto key = std::make_pair(shape, scope);
  auto [it, inserted] = shapes.try_emplace(key);
  if (!inserted) {
    if (!it->second)
      return error() << "cyclic demanded hardware static expression";
    return it->second.get();
  }
  llvm::scope_exit cleanup([&] { shapes.erase(key); });
  auto result = std::make_unique<TableShape>();
  for (auto raw : shape) {
    auto expr = dyn_cast<ac::StaticExprAttr>(raw);
    if (!expr || failed(ac::StaticExprAttr::verify(error, expr.getTree())))
      return error() << "table extent requires valid StaticExpr";
    auto value = evaluate(expr);
    if (failed(value))
      return failure();
    auto integer = dyn_cast<ac::MathIntAttr>(*value);
    if (!integer)
      return error() << "table extent requires integer";
    auto extent = ac::detail::appendTableExtent(integer, result->elementCount,
                                                error);
    if (failed(extent))
      return failure();
    result->dimensions.push_back(*extent);
  }
  cleanup.release();
  // Evaluation can recurse via type_width and rehash either map.
  return (shapes.find(key)->second = std::move(result)).get();
}

FailureOr<const PackedLayout *> PackedLayoutAnalysis::get(
    Type input, const BindingKey &scope, Operation *site, Resolve resolve,
    Evaluate evaluate) {
  auto resolved = resolve(input);
  if (failed(resolved))
    return failure();
  Type type = resolved->canonicalType;
  auto key = std::make_pair(type, scope);
  auto [it, inserted] = layouts.try_emplace(key);
  if (!inserted) {
    if (!it->second)
      return site->emitOpError("recursive packed struct layout");
    return it->second.get();
  }
  llvm::scope_exit cleanup([&] { layouts.erase(key); });
  auto result = std::make_unique<PackedLayout>();
  result->type = type;
  constexpr uint64_t maxWidth = std::numeric_limits<uint64_t>::max();
  if (auto bits = dyn_cast<ac::BitsType>(type)) {
    auto width = bits.getLiteralWidth();
    if (!width)
      return site->emitOpError("unresolved hardware static expression");
    result->width = llvm::APSInt(width.getCanonicalValue()).getZExtValue();
  } else if (isa<ac::EnumType>(type)) {
    // C1 validated the nominal declaration and its positive, finite width.
    auto width = resolved->declaration->getAttrOfType<ac::MathIntAttr>("width");
    result->width = llvm::APSInt(width.getCanonicalValue()).getZExtValue();
  } else if (isa<ac::StructType>(type)) {
    auto fields = resolved->declaration->getAttrOfType<ArrayAttr>("fields");
    if (!fields)
      return site->emitOpError("invalid struct field");
    result->fields.resize(fields.size());
    // Assign relative offsets from the least significant field upward.
    for (size_t i = fields.size(); i-- > 0;) {
      auto field = dyn_cast<DictionaryAttr>(fields[i]);
      if (!field || !field.getAs<TypeAttr>("type") ||
          !field.getAs<StringAttr>("name"))
        return site->emitOpError("invalid struct field");
      auto declaredType = field.getAs<TypeAttr>("type").getValue();
      auto child = get(declaredType, scope, site, resolve, evaluate);
      if (failed(child))
        return failure();
      if (result->width > maxWidth - (*child)->width)
        return site->emitOpError("packed width overflow");
      result->fields[i] = {field.getAs<StringAttr>("name"), declaredType,
                           result->width, *child};
      result->width += (*child)->width;
    }
  } else if (auto table = dyn_cast<ac::TableType>(type)) {
    auto shape = getShape(table.getShape(), scope, site, evaluate);
    if (failed(shape))
      return failure();
    auto element = get(table.getElementType(), scope, site, resolve, evaluate);
    if (failed(element))
      return failure();
    if ((*element)->width > maxWidth / (*shape)->elementCount)
      return site->emitOpError("table packed width overflow");
    result->table = {*shape, *element};
    result->width = (*shape)->elementCount * (*element)->width;
  } else {
    return site->emitOpError("unresolved type parameter in finite hardware layout");
  }
  cleanup.release();
  return (layouts.find(key)->second = std::move(result)).get();
}

} // namespace acir::analysis
