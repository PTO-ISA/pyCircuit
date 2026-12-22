// Collection/table member resolution and verification (B2 step-2 design
// r9): the HardwareAnalysis members and their helper cluster. The staged
// entries — the source-unit semantic walk in its symbolic-tolerant mode and
// HardwareAnalysis::verifyResolvedOperation at the binding tiers — run these
// members after the IX reroute severed the native staged calls
// (CollectionLocalVerifies.cpp keeps only local grammar).
#include "pycircuit/Dialect/ACIR/HardwareAnalysis.h"
#include "ACIRSourceContracts.h"
#include "pycircuit/Dialect/ACIR/ACIROps.h"

using namespace mlir;

namespace acir::ac {
namespace {

bool equivalentTypes(TypeRange lhs, TypeRange rhs) {
  if (lhs.size() != rhs.size())
    return false;
  for (auto [left, right] : llvm::zip(lhs, rhs))
    if (!areEquivalentHardwareTypes(left, right))
      return false;
  return true;
}
uint64_t indexWidth(uint64_t n) {
  return std::max<uint64_t>(1, llvm::APInt(64, n - 1).getActiveBits());
}
uint64_t countWidth(uint64_t n) {
  return std::max<uint64_t>(1, llvm::APInt(64, n).getActiveBits());
}
HardwareBindings scope(Operation *op) {
  HardwareBindings b;
  b.owner = op->getParentOfType<ModuleOp>();
  return b;
}
LogicalResult scalarRegion(Operation *op, TypeRange args, TypeRange results) {
  auto &region = op->getRegion(0);
  if (!region.hasOneBlock() || region.front().empty() ||
      !equivalentTypes(region.front().getArgumentTypes(), args) ||
      !isa<YieldOp>(region.front().back()))
    return op->emitOpError() << "requires isolated single block with matching "
                                "scalar arguments and ac.yield";
  if (!equivalentTypes(region.front().back().getOperandTypes(), results))
    return op->emitOpError()
           << "scalar region yield types do not match results";
  for (auto &nested : region.front().without_terminator())
    if (!isa<BitsConstantOp, BitsConstant4Op, BitsUnaryOp, BitsBinaryOp,
             BitsCompareOp, BitsSelectOp, BitsConcatOp, BitsExtractOp,
             BitsResizeOp, StructCreateOp, StructGetOp, EnumCreateOp,
             EnumToBitsOp, EnumFromBitsOp, ValueMergeOp>(nested) &&
        !(isa<TableMapOp>(op) &&
          isa<TableCreateOp, TableSplatOp, TableReadOp, TableGetOp, TableMapOp>(nested)))
      return nested.emitOpError()
             << "table region accepts only closed pure scalar operations";
  return success();
}
// A merge projects Struct fields only. A Table may be replaced as a whole,
// but the logical descendants of its element are not legal merge selectors.
FailureOr<analysis::FieldRef> mergeField(const analysis::FieldTree &root,
                                         ArrayAttr path, Operation *site) {
  if (!path)
    return site->emitOpError("merge requires static field paths");
  auto *node = &root;
  analysis::FieldID id = 0;
  unsigned ordinal = 0;
  for (auto raw : path) {
    auto name = dyn_cast<StringAttr>(raw);
    if (!name || name.getValue().empty() || !isa<StructType>(node->type))
      return site->emitOpError()
             << "merge path requires existing struct fields";
    auto *field = node->find(name);
    if (!field)
      return site->emitOpError() << "merge path names unknown field";
    ordinal = field - node->getFields().data();
    id += field->startID;
    node = field->child;
  }
  return analysis::FieldRef{&root, node, id, node->nodeCount, node->type,
                            ordinal};
}
FailureOr<llvm::APSInt> integerStatic(const HardwareAnalysis &a, Attribute raw,
                                      const HardwareBindings &b,
                                      Operation *site) {
  auto expr = dyn_cast_or_null<StaticExprAttr>(raw);
  if (!expr)
    return site->emitOpError() << "view parameter requires StaticExpr";
  auto value = a.evaluateStatic(expr, b, site);
  if (failed(value))
    return failure();
  auto integer = dyn_cast<MathIntAttr>(*value);
  if (!integer)
    return site->emitOpError() << "view parameter requires integer";
  return llvm::APSInt(integer.getCanonicalValue());
}
FailureOr<int64_t> signedStatic(const HardwareAnalysis &a, Attribute raw,
                                const HardwareBindings &b, Operation *site) {
  auto n = integerStatic(a, raw, b, site);
  if (failed(n))
    return failure();
  if (!n->isSignedIntN(64))
    return site->emitOpError() << "view parameter exceeds signed 64 bits";
  return n->getExtValue();
}
unsigned signedIntegerWidth(const llvm::APSInt &value) {
  // APInt signed remainder needs a zero sign bit for nonnegative APSInt
  // values whose highest stored bit is one.
  return value.getBitWidth() + unsigned(value.isUnsigned());
}
llvm::APInt extendInteger(const llvm::APSInt &value, unsigned bits) {
  return value.isUnsigned() ? value.zextOrTrunc(bits) : value.sextOrTrunc(bits);
}
FailureOr<uint64_t> rotateOffset(const HardwareAnalysis &a, Attribute raw,
                                 uint64_t extent, const HardwareBindings &b,
                                 Operation *site) {
  auto n = integerStatic(a, raw, b, site);
  if (failed(n))
    return failure();
  unsigned bits = std::max<unsigned>(65, signedIntegerWidth(*n));
  llvm::APInt modulus(bits, extent);
  auto remainder = extendInteger(*n, bits).srem(modulus);
  if (remainder.isNegative())
    remainder += modulus;
  return remainder.getZExtValue();
}
FailureOr<SmallVector<llvm::APSInt>> exactVector(const HardwareAnalysis &a,
                                                 Attribute raw,
                                                 const HardwareBindings &b,
                                                 Operation *site) {
  auto array = dyn_cast_or_null<ArrayAttr>(raw);
  if (!array)
    return site->emitOpError() << "view parameter requires StaticExpr array";
  SmallVector<llvm::APSInt> values;
  for (auto x : array) {
    auto n = integerStatic(a, x, b, site);
    if (failed(n))
      return failure();
    values.push_back(*n);
  }
  return values;
}
FailureOr<SmallVector<int64_t>> vectorStatic(const HardwareAnalysis &a,
                                             Attribute raw,
                                             const HardwareBindings &b,
                                             Operation *site) {
  auto arr = dyn_cast_or_null<ArrayAttr>(raw);
  if (!arr)
    return site->emitOpError() << "view parameter requires StaticExpr array";
  SmallVector<int64_t> values;
  for (auto x : arr) {
    auto n = signedStatic(a, x, b, site);
    if (failed(n))
      return failure();
    values.push_back(*n);
  }
  return values;
}
LogicalResult viewSchema(StringRef kind, DictionaryAttr p, unsigned rank,
                         Operation *site) {
  SmallVector<StringRef> names;
  if (kind == "reshape")
    names = {"shape"};
  else if (kind == "slice")
    names = {"offsets", "sizes", "strides"};
  else if (kind == "transpose")
    names = {"axes"};
  else if (kind == "rotate")
    names = {"axis", "offset"};
  else
    return site->emitOpError() << "unknown table view kind";
  if (p.size() != names.size())
    return site->emitOpError() << "view parameter inventory mismatch";
  for (auto name : names) {
    auto raw = p.get(name);
    if (!raw)
      return site->emitOpError() << "missing table view parameter " << name;
    if (kind == "rotate") {
      auto expr = dyn_cast<StaticExprAttr>(raw);
      if (!expr || failed(StaticExprAttr::verify(
                       [&] { return site->emitOpError(); }, expr.getTree())))
        return site->emitOpError() << "view parameter requires StaticExpr";
    } else {
      auto arr = dyn_cast<ArrayAttr>(raw);
      if (!arr || (kind != "reshape" && arr.size() != rank) || arr.empty())
        return site->emitOpError() << "view parameter rank mismatch";
      for (auto x : arr) {
        auto expr = dyn_cast<StaticExprAttr>(x);
        if (!expr || failed(StaticExprAttr::verify(
                         [&] { return site->emitOpError(); }, expr.getTree())))
          return site->emitOpError() << "view parameter requires StaticExpr";
      }
    }
  }
  return success();
}
FailureOr<SmallVector<uint64_t>>
viewShape(const HardwareAnalysis &a, StringRef kind, DictionaryAttr p,
          const analysis::TableShape &input, const HardwareBindings &b,
          Operation *site) {
  if (kind == "reshape") {
    auto shape = a.getShapeInfo(cast<ArrayAttr>(p.get("shape")), b, site);
    if (failed(shape))
      return failure();
    if ((*shape)->elementCount != input.elementCount)
      return site->emitOpError() << "reshape must preserve element count";
    return (*shape)->dimensions;
  }
  const auto &in = input.dimensions;
  SmallVector<uint64_t> out(in);
  if (kind == "slice") {
    auto offsets = exactVector(a, p.get("offsets"), b, site);
    auto sizes = exactVector(a, p.get("sizes"), b, site);
    auto strides = exactVector(a, p.get("strides"), b, site);
    if (failed(offsets) || failed(sizes) || failed(strides))
      return failure();
    if (offsets->size() != in.size() || sizes->size() != in.size() ||
        strides->size() != in.size())
      return site->emitOpError() << "view parameter rank mismatch";
    for (unsigned i = 0; i < in.size(); ++i) {
      auto &offset = (*offsets)[i], &size = (*sizes)[i],
           &stride = (*strides)[i];
      if (offset.isNegative() || size.isNegative() || size.isZero() ||
          stride.isNegative() || stride.isZero())
        return site->emitOpError() << "slice requires nonnegative offsets and "
                                      "positive sizes/strides";
      unsigned bits = std::max({offset.getBitWidth(), size.getBitWidth(),
                                stride.getBitWidth(), 65u}) *
                          2 +
                      1;
      auto last = extendInteger(offset, bits) +
                  (extendInteger(size, bits) - llvm::APInt(bits, 1)) *
                      extendInteger(stride, bits);
      if (last.uge(llvm::APInt(bits, in[i])))
        return site->emitOpError() << "slice exceeds table extent";
      out[i] = size.getZExtValue();
    }
  } else if (kind == "transpose") {
    auto axes = vectorStatic(a, p.get("axes"), b, site);
    if (failed(axes))
      return failure();
    if (axes->size() != in.size())
      return site->emitOpError() << "view parameter rank mismatch";
    SmallVector<bool> seen(in.size(), false);
    for (unsigned i = 0; i < in.size(); ++i) {
      auto axis = (*axes)[i];
      if (axis < 0 || uint64_t(axis) >= in.size() || seen[axis])
        return site->emitOpError()
               << "transpose axes must be a rank permutation";
      seen[axis] = true;
      out[i] = in[axis];
    }
  } else if (kind == "rotate") {
    auto axis = signedStatic(a, p.get("axis"), b, site);
    if (failed(axis))
      return failure();
    if (*axis < 0 || uint64_t(*axis) >= in.size())
      return site->emitOpError() << "rotate axis out of range";
    if (failed(rotateOffset(a, p.get("offset"), in[*axis], b, site)))
      return failure();
  }
  return out;
}

} // namespace

FailureOr<SmallVector<uint64_t>> HardwareAnalysis::resolveShape(
    ArrayAttr shape, const HardwareBindings &bindings, Operation *site) const {
  auto info = getShapeInfo(shape, bindings, site);
  if (failed(info))
    return failure();
  return (*info)->dimensions;
}
FailureOr<SmallVector<uint64_t>> HardwareAnalysis::getTableShape(
    TableType table, const HardwareBindings &bindings, Operation *site) const {
  auto info = getShapeInfo(table, bindings, site);
  if (failed(info))
    return failure();
  return (*info)->dimensions;
}
FailureOr<uint64_t> HardwareAnalysis::getTableSize(
    TableType table, const HardwareBindings &bindings, Operation *site) const {
  auto info = getShapeInfo(table, bindings, site);
  if (failed(info))
    return failure();
  return (*info)->elementCount;
}
FailureOr<uint64_t>
HardwareAnalysis::getViewSourceOrdinal(TableViewOp view, uint64_t ordinal,
                                       const HardwareBindings &bindings) const {
  auto in = getShapeInfo(view.getInput().getType(), bindings, view);
  auto out = getShapeInfo(view.getResult().getType(), bindings, view);
  if (failed(in) || failed(out))
    return failure();
  if (ordinal >= (*out)->elementCount)
    return view.emitOpError() << "view output ordinal out of range";
  auto p = view.getParameters();
  auto kind = view.getKind();
  if (kind == "reshape") {
    if ((*in)->elementCount != (*out)->elementCount)
      return view.emitOpError() << "reshape must preserve element count";
    return ordinal;
  }
  const auto &dims = (*in)->dimensions;
  if (dims.size() != (*out)->dimensions.size())
    return view.emitOpError() << "table.view result shape mismatch";
  auto coords = (*out)->coordinates(ordinal);
  auto source = coords;
  if (kind == "slice") {
    auto offsets = exactVector(*this, p.get("offsets"), bindings, view);
    auto strides = exactVector(*this, p.get("strides"), bindings, view);
    if (failed(offsets) || failed(strides))
      return failure();
    if (offsets->size() != dims.size() || strides->size() != dims.size())
      return view.emitOpError() << "view parameter rank mismatch";
    for (unsigned i = 0; i < source.size(); ++i) {
      unsigned bits =
          std::max<unsigned>(65, std::max((*offsets)[i].getBitWidth(),
                                          (*strides)[i].getBitWidth()) +
                                     64);
      source[i] =
          (extendInteger((*offsets)[i], bits) +
           llvm::APInt(bits, coords[i]) * extendInteger((*strides)[i], bits))
              .getZExtValue();
    }
  } else if (kind == "transpose") {
    auto axes = vectorStatic(*this, p.get("axes"), bindings, view);
    if (failed(axes))
      return failure();
    if (axes->size() != dims.size())
      return view.emitOpError() << "view parameter rank mismatch";
    for (auto [i, axis] : llvm::enumerate(*axes)) {
      if (axis < 0 || uint64_t(axis) >= dims.size())
        return view.emitOpError() << "transpose axes must be a rank permutation";
      source[axis] = coords[i];
    }
  } else if (kind == "rotate") {
    auto axis = signedStatic(*this, p.get("axis"), bindings, view);
    if (failed(axis) || *axis < 0 || uint64_t(*axis) >= dims.size())
      return failure();
    uint64_t extent = dims[*axis];
    auto shift = rotateOffset(*this, p.get("offset"), extent, bindings, view);
    if (failed(shift))
      return failure();
    source[*axis] = (coords[*axis] + *shift) % extent;
  }
  auto mapped = (*in)->ordinal(source);
  if (!mapped)
    return view.emitOpError() << "view source coordinate out of range";
  return *mapped;
}
LogicalResult HardwareAnalysis::normalizeMergeOperands(
    Type baseType, SmallVectorImpl<ArrayAttr> &paths,
    SmallVectorImpl<Value> &guards, SmallVectorImpl<Value> &values,
    const HardwareBindings &bindings, Operation *site) const {
  if (paths.size() != guards.size() || paths.size() != values.size())
    return site->emitOpError()
           << "merge paths, guards and values must have equal lengths";
  auto root = getFieldTree(baseType, bindings, site);
  if (failed(root))
    return failure();
  SmallVector<std::pair<analysis::FieldRef, size_t>> order;
  for (auto [i, path] : llvm::enumerate(paths)) {
    auto target = mergeField(**root, path, site);
    if (failed(target))
      return failure();
    order.emplace_back(*target, i);
  }
  // Preorder places every subtree in a contiguous range. Any overlapping
  // targets therefore include an overlapping adjacent pair after sorting.
  llvm::sort(order, [](const auto &a, const auto &b) {
    return a.first.id < b.first.id;
  });
  SmallVector<ArrayAttr> sortedPaths;
  SmallVector<Value> sortedGuards, sortedValues;
  const analysis::FieldRef *previous = nullptr;
  for (const auto &[target, i] : order) {
    if (previous && previous->overlaps(target))
      return site->emitOpError("merge paths overlap");
    previous = &target;
    sortedPaths.push_back(paths[i]);
    sortedGuards.push_back(guards[i]);
    sortedValues.push_back(values[i]);
  }
  paths.assign(sortedPaths.begin(), sortedPaths.end());
  guards.assign(sortedGuards.begin(), sortedGuards.end());
  values.assign(sortedValues.begin(), sortedValues.end());
  return success();
}
LogicalResult
HardwareAnalysis::verifyCollectionOperation(Operation *op,
                                            const HardwareBindings &bindings,
                                            bool requireResolved,
                                            llvm::function_ref<Value(BlockArgument)>
                                                additionalCapture,
                                            llvm::function_ref<std::optional<uint64_t>(Value)>
                                                ordinalLimit) const {
  auto error = [&] { return op->emitOpError(); };
  auto type = [&](Type t) { return resolveType(t, bindings, op); };
  auto equal = [&](Type a, Type b) -> LogicalResult {
    auto x = type(a), y = type(b);
    if (failed(x) || failed(y))
      return failure();
    return *x == *y ? success()
                    : LogicalResult(error() << "table payload type mismatch");
  };
  // In a template, defer a check at its first unresolved input. In a bound
  // operation go straight to the strict layout or parameter query.
  auto ready = [&](ArrayRef<Attribute> inputs) -> FailureOr<bool> {
    if (requireResolved)
      return true;
    for (Attribute input : inputs) {
      auto resolved = areStaticsResolved(input, bindings, op);
      if (failed(resolved) || !*resolved)
        return resolved;
    }
    return true;
  };
  // A successful null shape means a valid, still-symbolic template.
  using Shape = FailureOr<const analysis::TableShape *>;
  auto shape = [&](ArrayAttr s) -> Shape {
    auto known = ready({s});
    if (failed(known))
      return failure();
    if (*known)
      return getShapeInfo(s, bindings, op);
    if (failed(detail::shapeSchema(s, error)))
      return failure();
    return nullptr;
  };
  auto width = [&](BitsType t, uint64_t expected) -> LogicalResult {
    auto known = ready({t.getWidthSpec()});
    if (failed(known))
      return failure();
    if (!*known)
      return success();
    auto w = getPackedWidth(t, bindings, op);
    if (failed(w))
      return failure();
    return *w == expected
               ? success()
               : LogicalResult(error() << "table bit width mismatch: expected "
                                       << expected);
  };
  auto boundShape = [&](TableType t) -> Shape {
    auto known = ready({t.getShape()});
    if (failed(known))
      return failure();
    if (!*known)
      return nullptr;
    // Type binding can expose additional dimensions.
    return getShapeInfo(t, bindings, op);
  };
  for (Type t : op->getOperandTypes())
    if (auto table = dyn_cast<TableType>(t))
      if (failed(shape(table.getShape())))
        return failure();
  for (Type t : op->getResultTypes())
    if (auto table = dyn_cast<TableType>(t))
      if (failed(shape(table.getShape())))
        return failure();
  if (auto c = dyn_cast<CollectionOp>(op)) {
    if (failed(shape(c.getShape())))
      return failure();
    for (StringRef name : {"constrained", "banks", "bank_count", "one_hot",
                           "at_most_one", "no_reset", "allow_ram_mapping"})
      if (op->hasAttr(name))
        return error() << "unsupported collection layout or hint";
    if (auto layout = c.getLayoutAttr()) {
      ArrayAttr current = c.getShape();
      std::optional<analysis::TableShape> currentShape;
      for (auto raw : layout) {
        auto step = dyn_cast<DictionaryAttr>(raw);
        auto kind = step ? step.getAs<StringAttr>("kind") : StringAttr();
        auto parameters =
            step ? step.getAs<DictionaryAttr>("parameters") : DictionaryAttr();
        if (!step || step.size() != 2 || !kind || !parameters ||
            !llvm::is_contained(
                ArrayRef<StringRef>{"reshape", "transpose", "rotate"},
                kind.getValue()))
          return error() << "physical layout accepts only reshape, transpose "
                            "and rotate steps";
        if (failed(viewSchema(kind.getValue(), parameters, current.size(), op)))
          return failure();
        auto known = currentShape ? ready({parameters})
                                  : ready({current, parameters});
        if (failed(known))
          return failure();
        if (*known) {
          if (!currentShape) {
            auto in = getShapeInfo(current, bindings, op);
            if (failed(in))
              return failure();
            currentShape = **in;
          }
          auto out = viewShape(*this, kind.getValue(), parameters, *currentShape,
                               bindings, op);
          if (failed(out))
            return failure();
          // Physical layout steps preserve the count. Only this local copy
          // follows the permutation; cached shapes remain immutable.
          currentShape->dimensions = std::move(*out);
        } else {
          currentShape.reset();
        }
        // Even symbolic reshapes establish the rank for later schema checks.
        if (kind.getValue() == "reshape")
          current = cast<ArrayAttr>(parameters.get("shape"));
      }
    }
    return verifyInstance(c, bindings);
  }
  if (auto create = dyn_cast<TableCreateOp>(op)) {
    auto t = create.getResult().getType();
    auto info = boundShape(t);
    if (failed(info))
      return failure();
    if (*info && (*info)->elementCount != create.getInputs().size())
      return error() << "table.create input count must equal shape product";
    for (Value v : create.getInputs())
      if (failed(equal(v.getType(), t.getElementType())))
        return failure();
  } else if (auto splat = dyn_cast<TableSplatOp>(op)) {
    if (failed(shape(splat.getShape())))
      return failure();
    auto expected = TableType::get(op->getContext(), splat.getShape(),
                                   splat.getInput().getType());
    return equal(expected, splat.getResult().getType());
  } else if (auto map = dyn_cast<TableMapOp>(op)) {
    auto mapShape = shape(map.getShape());
    if (failed(mapShape))
      return failure();
    if (map.getResults().empty())
      return error() << "table.map requires shape and at least one result";
    // All three sets of shapes have passed schema and required extent checks.
    // A map has no element type of its own, so compare normalized extents.
    auto normalizeShape = [&](ArrayAttr dims) -> FailureOr<ArrayAttr> {
      SmallVector<Attribute> values;
      for (Attribute dim : dims) {
        auto normalized = tryEvaluateStatic(dim, bindings, op);
        if (failed(normalized))
          return failure();
        values.push_back(normalized->value);
      }
      return ArrayAttr::get(op->getContext(), values);
    };
    auto expected = normalizeShape(map.getShape());
    if (failed(expected))
      return failure();
    for (ValueRange values :
         {ValueRange(map.getTables()), ValueRange(map.getResults())})
      for (Value v : values) {
        auto actual = normalizeShape(cast<TableType>(v.getType()).getShape());
        if (failed(actual))
          return failure();
        if (*actual != *expected)
          return error() << "table shapes must match";
      }
    if (!map.getBody().empty() &&
        !map.getBody().front().getArguments().empty()) {
      auto ordinal =
          dyn_cast<BitsType>(map.getBody().front().getArgument(0).getType());
      if (!ordinal)
        return error() << "table.map ordinal requires bits";
      if (*mapShape &&
          failed(width(ordinal, indexWidth((*mapShape)->elementCount))))
        return failure();
    }
  } else if (auto view = dyn_cast<TableViewOp>(op)) {
    auto in = view.getInput().getType(), out = view.getResult().getType();
    if (failed(equal(in.getElementType(), out.getElementType())) ||
        failed(viewSchema(view.getKind(), view.getParameters(),
                          in.getShape().size(), op)))
      return failure();
    auto known = ready({in.getShape(), out.getShape(), view.getParameters()});
    if (failed(known))
      return failure();
    if (*known) {
      auto s = getShapeInfo(in, bindings, op),
           r = getShapeInfo(out, bindings, op);
      if (failed(s) || failed(r))
        return failure();
      auto expected = viewShape(*this, view.getKind(), view.getParameters(), **s,
                                bindings, op);
      if (failed(expected))
        return failure();
      if (*expected != (*r)->dimensions)
        return error() << "table.view result shape mismatch";
    }
  } else if (auto index = dyn_cast<TableIndexOp>(op)) {
    auto indexShape = shape(index.getShape());
    if (failed(indexShape))
      return failure();
    if (index.getCoords().size() != index.getShape().size())
      return error() << "table.index coordinate rank mismatch";
    if (*indexShape &&
        failed(width(index.getResult().getType(),
                     countWidth((*indexShape)->elementCount))))
      return failure();
  } else if (auto read = dyn_cast<TableReadOp>(op)) {
    auto input = read.getInput().getType();
    if (input.getShape().size() != 1 ||
        !isa<BitsType, StructType, EnumType>(input.getElementType()))
      return error() << "checked Table read requires a rank-one Table of finite elements";
    if (failed(equal(input.getElementType(), read.getValue().getType())) ||
        failed(detail::verifySourceTemplateType(*this, input, bindings, op)) ||
        failed(detail::verifySourceTemplateType(*this, read.getIndex().getType(), bindings, op)))
      return failure();
    auto known =
        ready({input.getShape(), read.getIndex().getType().getWidthSpec()});
    if (failed(known))
      return failure();
    if (*known)
      return verifySourceIndex(read.getIndex(), input, bindings, op,
                               additionalCapture, ordinalLimit);
  } else if (auto get = dyn_cast<TableGetOp>(op)) {
    if (failed(equal(get.getInput().getType().getElementType(),
                     get.getValue().getType())) ||
        failed(width(get.getInRange().getType(), 1)))
      return failure();
  } else if (auto match = dyn_cast<TableMatchOp>(op)) {
    auto info = boundShape(match.getInput().getType());
    if (failed(info))
      return failure();
    if (*info) {
      if (failed(width(match.getMask().getType(), (*info)->elementCount)))
        return failure();
      // Same width-one rejection the native verifyRegions used before the
      // r3 residual split, evaluated with the current bindings. Only runs
      // once the native region grammar has established the yield shape.
      auto &body = match.getBody();
      if (!body.empty() && !body.front().empty() &&
          isa<YieldOp>(body.front().back()) &&
          body.front().back().getNumOperands() == 1) {
        auto yielded =
            dyn_cast<BitsType>(body.front().back().getOperand(0).getType());
        if (!yielded)
          return match.emitOpError()
                 << "table.match predicate must yield one bit";
        auto w = getPackedWidth(yielded, bindings, match);
        if (failed(w))
          return failure();
        if (*w != 1)
          return match.emitOpError()
                 << "table.match predicate must yield one bit";
      }
    }
  } else if (auto choose = dyn_cast<TableChooseOp>(op)) {
    if (choose.getPolicy() != "first" ||
        (choose.getOrder() != "low" && choose.getOrder() != "high"))
      return error() << "table.choose accepts first policy and low/high order";
    for (StringRef name : {"key", "cursor", "min", "max", "round_robin"})
      if (op->hasAttr(name))
        return error() << "unsupported table.choose policy parameter";
    int64_t c = choose.getCount();
    if (c <= 0 || uint64_t(c) > std::numeric_limits<unsigned>::max() / 2 ||
        choose.getResults().size() != uint64_t(c) * 2)
      return error()
             << "table.choose requires 2*count results and positive count";
    auto match = choose.getMask().getDefiningOp<TableMatchOp>();
    if (!match || match.getInput() != choose.getInput())
      return error() << "table.choose mask must come from match of the same "
                        "table SSA value";
    auto info = boundShape(choose.getInput().getType());
    if (failed(info))
      return failure();
    if (*info) {
      auto n = (*info)->elementCount;
      if (uint64_t(c) > n)
        return error() << "table.choose count exceeds element count";
      if (failed(width(choose.getMask().getType(), n)))
        return failure();
      for (auto [i, v] : llvm::enumerate(choose.getResults()))
        if (failed(width(cast<BitsType>(v.getType()),
                         i < uint64_t(c) ? indexWidth(n) : 1)))
          return failure();
    }
  } else if (auto fold = dyn_cast<TableFoldOp>(op)) {
    if (!llvm::is_contained(
            ArrayRef<StringRef>{"add", "mul", "and", "or", "xor", "min", "max"},
            fold.getKind()))
      return error() << "unsupported closed table.fold kind";
    auto element = type(fold.getInput().getType().getElementType());
    if (failed(element))
      return failure();
    if (!isa<BitsType, TypeParamType>(*element))
      return error() << "table.fold requires unsigned bits elements";
    return equal(*element, fold.getResult().getType());
  } else if (auto merge = dyn_cast<ValueMergeOp>(op)) {
    if (merge.getPaths().size() != merge.getGuards().size() ||
        merge.getPaths().size() != merge.getValues().size())
      return error()
             << "merge paths, guards and values must have equal lengths";
    if (failed(equal(merge.getBase().getType(), merge.getNext().getType())) ||
        failed(width(merge.getEn().getType(), 1)))
      return failure();
    if (isa<TableType>(merge.getBase().getType()))
      for (Attribute raw : merge.getPaths()) {
        auto path = dyn_cast<ArrayAttr>(raw);
        if (!path || !path.empty())
          return error() << "whole-Table merge requires empty value paths";
      }
    auto root = getFieldTree(merge.getBase().getType(), bindings, op);
    if (failed(root))
      return failure();
    std::optional<analysis::FieldRef> previous;
    for (auto [i, raw] : llvm::enumerate(merge.getPaths())) {
      auto target = mergeField(**root, dyn_cast<ArrayAttr>(raw), op);
      if (failed(target))
        return failure();
      if (previous && previous->overlaps(*target))
        return error() << "merge paths overlap";
      if (previous && previous->id > target->id)
        return error() << "merge paths must follow declaration field order";
      if (failed(equal(target->type, merge.getValues()[i].getType())) ||
          failed(width(cast<BitsType>(merge.getGuards()[i].getType()), 1)))
        return failure();
      previous = *target;
    }
  }
  return success();
}

} // namespace acir::ac
