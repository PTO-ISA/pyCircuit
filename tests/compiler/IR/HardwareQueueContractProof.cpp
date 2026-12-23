#include "Compiler/HardwareEmitCommon.h"
#include "pycircuit/Dialect/ACIR/ACIRDialect.h"
#include "pycircuit/Dialect/ACIR/ACIROps.h"
#include "pycircuit/Dialect/ACIR/HWIRPackageValidation.h"
#include "pycircuit/Dialect/ACIR/HardwareAnalysis.h"

#include "mlir/IR/Builders.h"
#include "mlir/IR/SymbolTable.h"
#include "mlir/Parser/Parser.h"
#include "llvm/Support/raw_ostream.h"
#include <cstddef>
#include <limits>

using namespace mlir;
namespace ac = acir::ac;

namespace {

ac::InstanceOp fifo(ModuleOp package) {
  auto leaf = cast<ac::ModuleOp>(
      SymbolTable::lookupSymbolIn(package, "queues.fixture.Fifo"));
  return *leaf.getBody().front().getOps<ac::InstanceOp>().begin();
}

LogicalResult rejects(Operation *site, StringRef expectation,
                      llvm::function_ref<LogicalResult()> verify) {
  std::string diagnostics;
  {
    ScopedDiagnosticHandler capture(site->getContext(), [&](Diagnostic &error) {
      llvm::raw_string_ostream stream(diagnostics);
      error.print(stream);
      stream << '\n';
      return success();
    });
    if (failed(verify()) && StringRef(diagnostics).contains(expectation))
      return success();
  }
  return site->emitOpError("expected rejection containing '")
         << expectation << "'. Received: " << diagnostics;
}

void geometry(ac::InstanceOp queue, uint64_t depth, uint64_t latency) {
  Builder builder(queue.getContext());
  auto literal = [&](uint64_t value) {
    auto exemplar = cast<ac::StaticExprAttr>(queue.getParameters()[0]);
    NamedAttrList fields(exemplar.getTree());
    fields.set("origin", queue.getOccurrence());
    NamedAttrList number(exemplar.getTree().getAs<DictionaryAttr>("value"));
    number.set("value", ac::MathIntAttr::get(builder.getContext(),
                                            llvm::APSInt::getUnsigned(value)));
    fields.set("value", number.getDictionary(builder.getContext()));
    return ac::StaticExprAttr::get(builder.getContext(),
                                  fields.getDictionary(builder.getContext()));
  };
  queue->setAttr("parameters", builder.getArrayAttr({literal(depth), literal(latency)}));
}

LogicalResult checkSymbolicTiming(ModuleOp reference) {
  OwningOpRef<ModuleOp> package(cast<ModuleOp>(reference->clone()));
  auto queue = fifo(*package);
  auto owner = cast<ac::ModuleOp>(queue->getParentOp());
  Builder builder(queue.getContext());
  auto name = builder.getStringAttr("T");
  auto token = ac::TypeParamType::get(queue.getContext(),
                                    FlatSymbolRefAttr::get(owner.getSymNameAttr()),
                                    name);
  auto concrete = queue.getOperand(3).getType();
  queue.getOperand(3).setType(token);
  queue.getResult(2).setType(token);
  queue->setAttr("type_arguments", builder.getArrayAttr({TypeAttr::get(token)}));
  owner->setAttr("type_parameters", builder.getArrayAttr({name}));
  auto &block = owner.getBody().front();
  owner->setAttr("function_type",
                 TypeAttr::get(builder.getFunctionType(block.getArgumentTypes(),
                                                      block.back().getOperandTypes())));

  ac::HardwareAnalysis analysis(*package);
  ac::HardwareBindings bindings;
  bindings.owner = owner;
  auto check = [&] {
    return analysis.verifyQueueOperation(queue, bindings, /*requireResolved=*/false);
  };
  constexpr auto maximum = std::numeric_limits<uint64_t>::max();
  for (uint64_t latency : {3, 2}) {
    geometry(queue, maximum, latency);
    if (failed(rejects(queue, "logical timing storage bit count overflows u64", check)))
      return failure();
  }
  geometry(queue, maximum - 129, 2);
  if (failed(check()))
    return failure();
  geometry(queue, maximum / 2, 2);
  if (failed(check()))
    return failure();
  bindings.types["T"] = concrete;
  if (failed(rejects(queue, "combined logical storage bit count overflows u64", check)) ||
      failed(rejects(queue, "combined logical storage bit count overflows u64", [&] {
        return success(succeeded(analysis.resolveQueue(queue, bindings)));
      })))
    return failure();
  geometry(queue, 3, 2);
  auto result = analysis.resolveQueue(queue, bindings);
  if (failed(result) || result->storageBitCount != 3 ||
      result->timingStorageBitCount != 8)
    return queue.emitOpError("expected three payload bits and eight timing bits");
  return success();
}

LogicalResult checkFamilyCapacity(ModuleOp package) {
  auto queue = fifo(package);
  auto prepare = [&] {
    ac::HardwareAnalysis analysis(package);
    acir::compiler::HardwareEmitContext emitter(package, analysis);
    return emitter.prepare();
  };
  const uint64_t depth = std::numeric_limits<std::ptrdiff_t>::max() / 150;
  geometry(queue, depth, 1);
  if (failed(ac::verifyHardwarePackage(package)) || failed(prepare()))
    return failure();
  geometry(queue, depth, 2);
  if (failed(ac::verifyHardwarePackage(package)))
    return failure();
  return rejects(queue, "the current Runtime object capacity", prepare);
}

LogicalResult checkUnselectedCapacity(ModuleOp reference) {
  OwningOpRef<ModuleOp> package(cast<ModuleOp>(reference->clone()));
  auto queue = fifo(*package);
  auto unused = cast<ac::ModuleOp>(queue->getParentOp()->clone());
  OpBuilder builder = OpBuilder::atBlockEnd(package->getBody());
  builder.insert(unused);
  auto name = builder.getStringAttr("queues.fixture.Unused");
  unused->setAttr("sym_name", name);
  auto unselected = *unused.getBody().front().getOps<ac::InstanceOp>().begin();
  NamedAttrList occurrence(unselected.getOccurrence());
  NamedAttrList site(unselected.getOccurrence().getAs<DictionaryAttr>("site"));
  site.set("definition", FlatSymbolRefAttr::get(name));
  occurrence.set("site", site.getDictionary(builder.getContext()));
  unselected->setAttr("occurrence", occurrence.getDictionary(builder.getContext()));
  auto prepare = [&] {
    ac::HardwareAnalysis analysis(*package);
    acir::compiler::HardwareEmitContext emitter(*package, analysis);
    return emitter.prepare();
  };
  geometry(unselected, 1, 2);
  if (failed(ac::verifyHardwarePackage(*package)) || failed(prepare()))
    return failure();
  geometry(unselected, std::numeric_limits<std::ptrdiff_t>::max() / 30, 2);
  if (failed(ac::verifyHardwarePackage(*package)))
    return failure();
  return rejects(unselected, "the current Runtime object capacity", prepare);
}

LogicalResult checkTrustedBuiltin(ModuleOp package) {
  auto queue = fifo(package);
  auto imported = cast<ac::ModuleImportOp>(
      SymbolTable::lookupSymbolIn(package, queue.getCalleeAttr().getValue()));
  Builder builder(queue.getContext());
  auto check = [&] { return ac::verifyHardwarePackage(package); };
  auto checkQueue = [&] {
    ac::HardwareAnalysis analysis(package);
    ac::HardwareBindings bindings;
    bindings.owner = queue->getParentOp();
    return analysis.verifyQueueOperation(queue, bindings);
  };

  Attribute kind = imported->removeAttr("primitive_kind");
  if (failed(rejects(queue, "unresolved ordinary module import", check)) ||
      failed(rejects(queue, "trusted builtin import", checkQueue)))
    return failure();
  imported->setAttr("primitive_kind", builder.getStringAttr("fifo_downstream_pop"));
  if (failed(rejects(queue, "trusted FIFO requires its canonical builtin symbol", check)))
    return failure();
  imported->setAttr("primitive_kind", kind);

  auto signature = imported.getFunctionType();
  auto wide = ac::BitsType::get(builder.getContext(),
                               ac::MathIntAttr::get(builder.getContext(), llvm::APSInt::getUnsigned(8)));
  for (unsigned position : {0, 1, 2, 4, 5, 6, 8}) {
    SmallVector<Type> inputs(signature.getInputs()), results(signature.getResults());
    const bool input = position < inputs.size();
    if (input)
      inputs[position] = wide;
    else
      results[position - inputs.size()] = wide;
    imported->setAttr("function_type",
                      TypeAttr::get(builder.getFunctionType(inputs, results)));
    StringRef diagnostic = input ? "trusted primitive control pin must be one bit"
                                 : "trusted FIFO status output must be one bit";
    if (failed(rejects(queue, diagnostic, check)))
      return failure();
  }
  imported->setAttr("function_type", TypeAttr::get(signature));
  return check();
}

} // namespace

int main(int argc, char **argv) {
  if (argc != 2) {
    llvm::errs() << "expected a final FIFO family fixture\n";
    return 2;
  }
  MLIRContext context;
  context.loadDialect<ac::ACIRDialect>();
  auto package = parseSourceFile<ModuleOp>(argv[1], &context);
  if (!package || failed(ac::verifyHardwarePackage(*package)) ||
      failed(checkSymbolicTiming(*package)) || failed(checkTrustedBuiltin(*package)) ||
      failed(checkUnselectedCapacity(*package)) || failed(checkFamilyCapacity(*package)))
    return 1;
  llvm::outs() << "verified symbolic FIFO timing, family capacity and final pin authority\n";
  return 0;
}
