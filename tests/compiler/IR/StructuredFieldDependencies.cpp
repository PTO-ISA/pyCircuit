#include "pycircuit/Dialect/ACIR/ACIRDialect.h"
#include "pycircuit/Dialect/GFIR/GFIRDialect.h"
#include "pycircuit/Dialect/GFIR/StructuredProgram.h"

#include "mlir/Dialect/Arith/IR/Arith.h"
#include "mlir/Dialect/Func/IR/FuncOps.h"
#include "mlir/Dialect/SCF/IR/SCF.h"
#include "mlir/IR/BuiltinOps.h"
#include "mlir/Parser/Parser.h"
#include "llvm/ADT/SmallSet.h"
#include "llvm/Support/JSON.h"
#include "llvm/Support/raw_ostream.h"

int main(int argc, char **argv) {
  if (argc != 2) {
    llvm::errs() << "usage: pycircuit-test-field-dependencies <Structured GFIR>\n";
    return 2;
  }
  mlir::DialectRegistry registry;
  registry.insert<acir::ac::ACIRDialect, acir::gfir::GFIRDialect,
                  mlir::arith::ArithDialect, mlir::func::FuncDialect,
                  mlir::scf::SCFDialect>();
  mlir::MLIRContext context(registry);
  auto package = mlir::parseSourceFile<mlir::ModuleOp>(argv[1], &context);
  if (!package)
    return 1;
  auto plan = acir::gfir::analyzeStructured(*package);
  if (mlir::failed(plan))
    return 1;

  const auto &root = plan->definitions[plan->rootIndex];
  auto module = root.module;
  llvm::json::Array outputs;
  for (const auto &field : root.outputs) {
    llvm::SmallSet<unsigned, 8> seen;
    llvm::json::Array inputs, path;
    for (mlir::StringAttr item : field.port.path)
      path.push_back(item.getValue());
    for (unsigned index : field.inputs) {
      const auto input = mlir::cast<mlir::BlockArgument>(
          root.wires[index].endpoint.value);
      if (seen.insert(input.getArgNumber()).second)
        inputs.push_back(input.getArgNumber());
    }
    auto name = mlir::cast<mlir::StringAttr>(
        module.getOutputNames()[field.port.port]);
    outputs.push_back(llvm::json::Object{
        {"name", name.getValue()}, {"path", std::move(path)},
        {"inputs", std::move(inputs)}});
  }
  llvm::outs() << llvm::json::Value(llvm::json::Object{

      {"explicit_domains", root.explicitDomains}, {"outputs", std::move(outputs)}})
               << '\n';
}
