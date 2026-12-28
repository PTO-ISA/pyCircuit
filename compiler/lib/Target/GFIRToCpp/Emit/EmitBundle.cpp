#include "Target/GFIRToCpp/Emit/Emit.h"

#include "Target/GFIRToCpp/Emit/EmitPorts.h"
#include "Target/GFIRToCpp/Emit/Project.h"
#include "Target/GFIRToCpp/Model/TypedPlan.h"
#include "Target/GFIRToCpp/Support/CppSupport.h"

using namespace mlir;
using acir::target::EmitResult;
using acir::target::SourceOwner;

namespace acir::gfir_to_cpp {
namespace {

constexpr llvm::StringRef kSystemHeaderPath = "system.hpp";
constexpr llvm::StringRef kSystemSourcePath = "system.cpp";
constexpr llvm::StringRef kSimulationMainPath = "simulation_main.cpp";
constexpr llvm::StringRef kConfigPath = "config.json";

} // namespace

FailureOr<EmitResult> emitBundle(const CppModel &model) {
  EmitResult result;
  const Module &root = model.modules[model.rootModule];
  result.rootDefinition = root.symbol;
  result.rootSource = root.source;
  result.resetSemantics = model.resetSemantics;
  auto emitError = [&] { return root.op->emitOpError(); };
  auto add = [&](std::string path, llvm::StringRef role, std::string text,
                 std::vector<std::string> definitions,
                 std::optional<SourceOwner> owner) -> FailureOr<unsigned> {
    return result.addFile({std::move(path), role.str(), std::move(text),
                           std::move(definitions)},
                          std::move(owner), emitError);
  };
  // Module files in output order: every definition after the ones it
  // instantiates. A build compiles the implementations in this order and the
  // system implementation last.
  for (unsigned index = 0; index < model.modules.size(); ++index) {
    const Module &module = model.modules[index];
    auto files = emitScheduled(model, index);
    if (failed(files))
      return failure();
    auto header = add(module.headerPath, kHeader, std::move(files->header),
                      {module.symbol}, module.source);
    auto source = add(module.sourcePath, kSource, std::move(files->source),
                      {module.symbol}, module.source);
    if (failed(header) || failed(source) ||
        failed(result.addCompileFile(*source, emitError)))
      return failure();
  }
  // The files the compiler owns belong to no Python source.
  auto supportText = emitRuntimeSupport(model);
  supportText += typedSupport(*model.hierarchy);
  if (model.parallelWaves)
    supportText += emitParallelSupport();
  auto support = add(kSupportPath.str(), kSupport, std::move(supportText),
                     {}, std::nullopt);
  auto systemSource = emitSystemSource(model);
  if (failed(systemSource))
    return failure();
  const bool external = model.ports.has_value();
  auto header = external ? emitPortsHeader(*model.ports) : emitSystemHeader();
  auto systemHeader = add(external ? "pycircuit_system.hpp" : kSystemHeaderPath.str(),
                          kSystemHeader, std::move(header), {}, std::nullopt);
  auto system = add(kSystemSourcePath.str(), kSystemSource,
                    std::move(*systemSource), {}, std::nullopt);
  auto driver = add(kSimulationMainPath.str(), kSimulationMain,
                    external ? "" : emitDriver(), {}, std::nullopt);
  auto config = add(kConfigPath.str(), kConfig, external ? "" : simulationConfig().str(), {},
                    std::nullopt);
  if (failed(support) || failed(systemHeader) || failed(system) ||
      failed(driver) || failed(config) ||
      failed(result.addCompileFile(*system, emitError)))
    return failure();
  // What only this backend knows about the project.
  result.extras.insert_or_assign("layout", llvm::json::Value("split-files"));
  result.extras.insert_or_assign("root_cpp_name",
                                 llvm::json::Value(root.qualifiedName()));
  if (failed(result.validate(emitError)))
    return failure();
  return result;
}

} // namespace acir::gfir_to_cpp
