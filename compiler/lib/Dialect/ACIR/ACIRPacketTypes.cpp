#include "Dialect/ACIR/ACIRSourceContracts.h"
#include "mlir/IR/Builders.h"
#include "mlir/IR/Diagnostics.h"
#include "mlir/IR/DialectImplementation.h"
#include "pycircuit/Dialect/ACIR/ACIRTypes.h"
using namespace mlir;
namespace acir::ac {
namespace {
MathIntAttr literalInteger(StaticExprAttr expression) {
  if (!expression)
    return {};
  DictionaryAttr tree = expression.getTree();
  auto kind = tree ? tree.getAs<StringAttr>("kind") : StringAttr();
  auto value = tree ? tree.getAs<DictionaryAttr>("value") : DictionaryAttr();
  auto valueKind = value ? value.getAs<StringAttr>("kind") : StringAttr();
  auto integer = value ? value.getAs<MathIntAttr>("value") : MathIntAttr();
  if (!kind || kind.getValue() != "literal" || !valueKind ||
      valueKind.getValue() != "integer")
    return {};
  return integer;
}

bool isPositive(MathIntAttr integer) {
  StringRef value = integer.getCanonicalValue();
  return value != "0" && !value.starts_with('-');
}
} // namespace
} // namespace acir::ac

namespace acir::ac {

namespace detail {
FailureOr<uint64_t> appendTableExtent(MathIntAttr value, uint64_t &product,
                                      EmitError error) {
  llvm::APSInt n(value.getCanonicalValue());
  if (n.isNegative() || n.isZero() || n.getActiveBits() > 63)
    return error() << "table extent must be positive and fit signed 64 bits";
  uint64_t extent = n.getZExtValue();
  if (product > uint64_t(std::numeric_limits<int64_t>::max()) / extent)
    return error() << "table element count exceeds signed 64 bits";
  product *= extent;
  return extent;
}

LogicalResult shapeSchema(ArrayAttr shape,
                          function_ref<InFlightDiagnostic()> error) {
  if (!shape || shape.empty())
    return error() << "table shape requires positive rank";
  uint64_t product = 1;
  for (auto raw : shape) {
    auto expr = dyn_cast<StaticExprAttr>(raw);
    if (!expr || failed(StaticExprAttr::verify(error, expr.getTree())))
      return error() << "table extent requires valid StaticExpr";
    auto tree = expr.getTree();
    auto value = tree.getAs<DictionaryAttr>("value");
    auto literal = value ? value.getAs<MathIntAttr>("value") : MathIntAttr();
    if (literal && failed(appendTableExtent(literal, product, error)))
      return failure();
  }
  return success();
}
} // namespace detail

LogicalResult StructType::verify(llvm::function_ref<InFlightDiagnostic()> error,
                                 StringAttr name) {
  if (!name || name.getValue().empty() || name.getValue().contains('\0'))
    return error() << "struct type requires a nonempty nominal name";
  return success();
}
LogicalResult
TypeParamType::verify(llvm::function_ref<InFlightDiagnostic()> error,
                      FlatSymbolRefAttr owner, StringAttr name) {
  if (!owner || !name || name.getValue().empty() ||
      name.getValue().contains('\0'))
    return error() << "type parameter requires owner and nonempty name";
  return success();
}
namespace {
LogicalResult resourcePayload(llvm::function_ref<InFlightDiagnostic()> error,
                              Type payload) {
  if (!isa<BitsType, StructType, EnumType, TableType, TypeParamType>(payload))
    return error() << "resource payload must be hardware data, not a resource or module reference";
  return success();
}
}
LogicalResult PrimitiveType::verify(llvm::function_ref<InFlightDiagnostic()> error, Type payload) {
  return resourcePayload(error, payload);
}
LogicalResult StateType::verify(llvm::function_ref<InFlightDiagnostic()> error, Type payload) {
  return resourcePayload(error, payload);
}
LogicalResult QueueType::verify(llvm::function_ref<InFlightDiagnostic()> error, Type payload) {
  return resourcePayload(error, payload);
}
LogicalResult ModuleRefType::verify(llvm::function_ref<InFlightDiagnostic()> error,
                                   FlatSymbolRefAttr module) {
  if (!module || module.getValue().empty() || module.getValue().contains('\0'))
    return error() << "module reference requires a nonempty module symbol";
  return success();
}

Type BitsType::parse(AsmParser &parser) {
  if (failed(parser.parseLess()))
    return {};
  auto position = parser.getCurrentLocation();
  auto error = [&] { return parser.emitError(position); };
  if (succeeded(parser.parseOptionalMinus())) {
    error() << "bits width must be positive";
    return {};
  }

  llvm::APInt magnitude;
  Attribute spec;
  if (auto parsed = parser.parseOptionalDecimalInteger(magnitude);
      parsed.has_value()) {
    if (failed(*parsed))
      return {};
    if (*position.getPointer() == '0' && position.getPointer()[1] >= '0' &&
        position.getPointer()[1] <= '9') {
      error() << "bits width must not have leading zeroes";
      return {};
    }
    spec = MathIntAttr::get(
        parser.getContext(),
        llvm::APSInt(std::move(magnitude), /*isUnsigned=*/true));
  } else {
    StaticExprAttr expression;
    if (succeeded(parser.parseOptionalLess())) {
      DictionaryAttr tree;
      if (failed(parser.parseAttribute(tree)) || failed(parser.parseGreater()))
        return {};
      expression = StaticExprAttr::getChecked(error, parser.getContext(), tree);
      if (!expression)
        return {};
    } else if (failed(parser.parseAttribute(expression))) {
      return {};
    }
    spec = expression;
    if (expression.getTree().size() == 2)
      if (auto integer = literalInteger(expression);
          integer && isPositive(integer) &&
          expression.getTree().getAs<DictionaryAttr>("value").size() == 2)
        spec = integer;
  }
  if (failed(parser.parseGreater()))
    return {};
  return getChecked(error, parser.getContext(), spec);
}

void BitsType::print(AsmPrinter &printer) const {
  printer << '<';
  if (auto integer = dyn_cast<MathIntAttr>(getWidthSpec()))
    printer << integer.getCanonicalValue();
  else
    cast<StaticExprAttr>(getWidthSpec()).print(printer);
  printer << '>';
}

MathIntAttr BitsType::getLiteralWidth() const {
  if (auto integer = dyn_cast_or_null<MathIntAttr>(getWidthSpec()))
    return integer;
  return literalInteger(dyn_cast_or_null<StaticExprAttr>(getWidthSpec()));
}

StaticExprAttr BitsType::getWidth() const {
  if (auto expression = dyn_cast<StaticExprAttr>(getWidthSpec()))
    return expression;
  Builder builder(getContext());
  auto value = builder.getDictionaryAttr(
      {builder.getNamedAttr("kind", builder.getStringAttr("integer")),
       builder.getNamedAttr("value", getWidthSpec())});
  auto tree = builder.getDictionaryAttr(
      {builder.getNamedAttr("kind", builder.getStringAttr("literal")),
       builder.getNamedAttr("value", value)});
  return StaticExprAttr::get(getContext(), tree);
}

LogicalResult
BitsType::verify(llvm::function_ref<InFlightDiagnostic()> emitError,
                 Attribute spec) {
  auto integer = dyn_cast_or_null<MathIntAttr>(spec);
  if (!integer) {
    auto expression = dyn_cast_or_null<StaticExprAttr>(spec);
    if (!expression ||
        failed(StaticExprAttr::verify(emitError, expression.getTree())))
      return emitError() << "bits width requires an integer or valid StaticExpr";
    integer = literalInteger(expression);
  }
  if (integer && !isPositive(integer))
    return emitError() << "bits width must be positive";
  return success();
}


LogicalResult EnumType::verify(llvm::function_ref<InFlightDiagnostic()> error,
                               StringAttr name) {
  if (!name || name.getValue().empty() || name.getValue().contains('\0'))
    return error() << "enum type requires a nonempty nominal name";
  return success();
}

LogicalResult TableType::verify(function_ref<InFlightDiagnostic()> error,
                                ArrayAttr shape, Type elementType) {
  if (failed(detail::shapeSchema(shape, error)))
    return failure();
  if (!isa<BitsType, StructType, EnumType, TypeParamType, TableType>(elementType))
    return error() << "table element must be bits, struct, enum or type parameter";
  return success();
}

} // namespace acir::ac
