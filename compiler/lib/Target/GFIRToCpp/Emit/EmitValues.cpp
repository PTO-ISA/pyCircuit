#include "Target/GFIRToCpp/Emit/EmitValues.h"
#include "Target/GFIRToCpp/Emit/EmitTables.h"
#include "Target/GFIRToCpp/Support/CppSupport.h"
#include "pycircuit/Dialect/ACIR/ACIRDialect.h"
#include "llvm/ADT/APSInt.h"
#include "llvm/ADT/StringSwitch.h"

using namespace mlir;
namespace acir::gfir_to_cpp {
namespace {
std::optional<llvm::APInt> knownInteger(Operation *op) {
  if (auto constant = dyn_cast_or_null<ac::BitsConstantOp>(op)) {
    if (auto number = ac::directBitsConstantInteger(constant.getValue())) {
      llvm::APSInt value(number.getCanonicalValue());
      if (!value.isNegative())
        return value;
    }
  } else if (auto pattern = dyn_cast_or_null<ac::BitsConstant4Op>(op)) {
    StringRef text = pattern.getPattern();
    if (!text.empty() && text.find_first_not_of("01") == StringRef::npos)
      return llvm::APInt(text.size(), text, 2);
  }
  return std::nullopt;
}
} // namespace

FailureOr<std::string> typedExpression(const TypedPlan &plan, OpResult result,
                                       ArrayRef<std::string> args) {
  Operation *op = result.getOwner();
  auto type = result.getType();
  const std::string &cpp = plan.type(type);
  if (isa<ac::ValueZeroOp>(op))
    return cpp + "{}";
  if (isa<ac::TableCreateOp, ac::TableSplatOp, ac::TableGetOp, ac::TableReadOp,
          ac::TableIndexOp, ac::TableViewOp, ac::TableMapOp>(op))
    return tableExpression(plan, result, args);
  if (isa<ac::BitsConstantOp, ac::BitsConstant4Op>(op)) {
    auto value = knownInteger(op);
    if (!value)
      return op->emitOpError("expected a two-state integer constant without X/Z");
    if (value->getActiveBits() <= 64)
      return cpp + "(" + std::to_string(value->getZExtValue()) + "ULL)";
    // Bits initializer lists take the low word first.
    std::vector<std::string> words;
    for (unsigned i = 0; i < value->getActiveWords(); ++i)
      words.push_back(std::to_string(value->getRawData()[i]) + "ULL");
    return cpp + "{" + target::join(words, ", ") + "}";
  }
  if (auto create = dyn_cast<ac::EnumCreateOp>(op)) {
    auto member = identifier(create.getMember());
    if (member == StringRef(cpp).rsplit("::").second)
      member = target::encodedIdentifier(create.getMember());
    return cpp + "::" + member;
  }
  if (isa<ac::EnumToBitsOp>(op))
    return "(" + args[0] + ").pyc_code";
  if (auto from = dyn_cast<ac::EnumFromBitsOp>(op)) {
    if (result.getResultNumber() == 0)
      return cpp + "{" + args[0] + "}";
    return cpp + "(" + plan.type(from.getValue().getType()) +
           "::pyc_member(" + args[0] + "))";
  }
  if (isa<ac::StructCreateOp>(op))
    return cpp + "{" + target::join(args, ", ") + "}";
  if (auto get = dyn_cast<ac::StructGetOp>(op))
    return args[0] + "." + identifier(get.getField());
  if (isa<gfir::OrdinalBitsOp>(op))
    return cpp + "(" + args[0] + ")";
  if (isa<ac::BitsConcatOp>(op))
    return "gfsim::concat(" + target::join(args, ", ") + ")";
  if (isa<ac::BitsSelectOp>(op))
    return "(" + args[0] + ".toBool() ? " + args[1] + " : " + args[2] + ")";
  if (auto unary = dyn_cast<ac::BitsUnaryOp>(op)) {
    if (unary.getOpcode() == "not")
      return "(~" + args[0] + ")";
  }
  if (auto resize = dyn_cast<ac::BitsResizeOp>(op)) {
    auto mode = resize.getMode();
    if (mode == "trunc" || mode == "zext" || mode == "sext")
      return "gfsim::" + mode.str() + "<" + cpp + "::kWidth" +
             ">(" + args[0] + ")";
  }
  if (isa<ac::BitsExtractOp>(op)) {
    if (auto low = literalInteger(op->getAttr("low")))
      return "gfsim::extract<" + cpp + "::kWidth" + ">(" +
             args[0] + ", " + std::to_string(*low) + ")";
  }
  if (auto binary = dyn_cast<ac::BitsBinaryOp>(op)) {
    auto code = binary.getOpcode();
    auto sign = llvm::StringSwitch<StringRef>(code)
                    .Case("add", "+").Case("sub", "-").Case("mul", "*")
                    .Case("or", "|").Case("and", "&").Case("xor", "^").Default("");
    if (!sign.empty())
      return "(" + args[0] + " " + sign.str() + " " + args[1] + ")";
    if (code == "shl" || code == "lshr" || code == "ashr")
      return "gfsim::" + code.str() + "(" + args[0] +
             ", pyc_model::amount(" + args[1] + "))";
    if (code == "udiv" || code == "urem") {
      auto divisor = knownInteger(binary.getRhs().getDefiningOp());
      if (!divisor || divisor->isZero())
        return op->emitOpError("division may produce an unknown value");
      return "gfsim::" + code.str() + "(" + target::join(args, ", ") + ")";
    }
  }
  if (auto compare = dyn_cast<ac::BitsCompareOp>(op)) {
    auto pred = compare.getPredicate();
    auto sign = llvm::StringSwitch<StringRef>(pred)
                    .Cases("eq", "case_eq", "==").Case("ne", "!=")
                    .Case("ult", "<").Case("ule", "<=")
                    .Case("ugt", ">").Case("uge", ">=").Default("");
    if (!sign.empty())
      return cpp + "(" + args[0] + " " + sign.str() + " " + args[1] + ")";
    if (pred == "slt" || pred == "sge" || pred == "sgt" || pred == "sle") {
      bool reverse = pred == "sgt" || pred == "sle";
      bool invert = pred == "sge" || pred == "sle";
      return cpp + "(" + (invert ? "!" : "") + "gfsim::slt(" +
             args[reverse] + ", " + args[!reverse] + "))";
    }
  }
  return op->emitOpError("unsupported scheduled expression");
}
} // namespace acir::gfir_to_cpp
