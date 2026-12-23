#include "ExecutionProjection.h"
#include "mlir/IR/BuiltinAttributes.h"
#include "mlir/IR/Operation.h"

using namespace mlir;

namespace acir::compiler {

LogicalResult validateExecutionModelDeclaration(Operation *owner, Attribute raw) {
  if (!raw)
    return success();
  if (auto dictionary = dyn_cast<DictionaryAttr>(raw)) {
    if (auto profile = dictionary.getAs<StringAttr>("profile")) {
      auto state = dictionary.getAs<IntegerAttr>("state_output");
      if (profile.getValue() != "clocked_fixedpoint_v1" ||
          dictionary.size() != 2 || !state || state.getInt() < 0 ||
          state.getInt() > 7)
        return owner->emitOpError(
            "clocked fixed-point declaration requires its profile and finite "
            "state_output ordinal");
      return success();
    }
  }
  auto contract = dyn_cast<DictionaryAttr>(raw);
  if (!contract || contract.size() != 13)
    return owner->emitOpError(
        "execution model requires its complete closed role/timing declaration");
  for (StringRef key :
       {"worker", "ingress", "egress", "process", "snapshot", "submit", "take",
        "transfer", "enabled", "valid", "accepted", "wait_state"}) {
    auto value = contract.getAs<StringAttr>(key);
    if (!value || (value.getValue().empty() && key != "wait_state"))
      return owner->emitOpError()
             << "execution model requires a literal role: " << key;
  }
  auto interval = contract.getAs<IntegerAttr>("interval");
  if (!interval || (interval.getInt() != 1 && interval.getInt() != 2) ||
      ((interval.getInt() == 1) !=
       contract.getAs<StringAttr>("wait_state").getValue().empty()))
    return owner->emitOpError("execution model admits II1 or II2 with matching "
                              "private wait-state ownership");
  if (contract.getAs<StringAttr>("accepted") ==
      contract.getAs<StringAttr>("wait_state"))
    return owner->emitOpError("architectural acceptance and private waiting "
                              "require distinct state owners");
  return success();
}

} // namespace acir::compiler
