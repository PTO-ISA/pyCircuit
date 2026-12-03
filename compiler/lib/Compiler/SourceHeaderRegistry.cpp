#include "SourceHeaderHelpers.h"
#include "SourceNamespace.h"
#include "SourceUnit.h"
#include "pycircuit/Dialect/ACIR/SourceUnitValidation.h"
#include "pycircuit/Dialect/ACIR/SourceMethodAnalysis.h"
#include "pycircuit/Dialect/ACIR/SourceHelperAnalysis.h"
#include "pycircuit/Dialect/SAC/SACOps.h"

#include "mlir/IR/Builders.h"
#include "mlir/IR/OperationSupport.h"
#include "mlir/IR/SymbolTable.h"
#include "llvm/ADT/APSInt.h"
#include "llvm/ADT/DenseSet.h"
#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/StringSet.h"

#include <algorithm>
#include <functional>
#include <tuple>

using namespace mlir;

namespace acir::compiler {
namespace {

std::string moduleName(DictionaryAttr owner) {
  StringRef package = owner.getAs<StringAttr>("package").getValue();
  StringRef path = owner.getAs<StringAttr>("path").getValue();
  SmallVector<StringRef> parts;
  path.drop_back(3).split(parts, '/');
  if (!parts.empty() && parts.back() == "__init__")
    parts.pop_back();
  std::string result = package.str();
  for (StringRef part : parts) {
    if (!result.empty())
      result.push_back('.');
    result.append(part);
  }
  return result;
}

StringRef symbolName(Operation *operation) {
  auto name =
      operation->getAttrOfType<StringAttr>(SymbolTable::getSymbolAttrName());
  return name ? name.getValue() : StringRef();
}

std::string exportKey(StringRef module, StringRef name) {
  return (Twine(module) + "::" + name).str();
}

LogicalResult verifyModuleReexports(
    const llvm::StringMap<DictionaryAttr> &reexports,
    const SourceHeaderRegistry &registry, ac::detail::EmitError emitError) {
  // Namespace import verification already matched each edge's canonical
  // target. Follow those edges to the actual owner's published declaration.
  llvm::StringSet<> verified;
  for (const auto &entry : reexports) {
    if (verified.contains(entry.getKey()))
      continue;
    auto target = entry.getValue().getAs<FlatSymbolRefAttr>("target");
    auto module = dyn_cast_or_null<sac::ModuleImportOp>(
        registry.lookupDeclaration(target));
    if (!module)
      return emitError() << "short SAC re-export does not name a Module authority: "
                         << target;
    auto owner = ac::detail::declarationSourceOwner(module);
    llvm::SmallDenseSet<StringRef> visiting;
    auto binding = reexports.find(entry.getKey());
    while (binding != reexports.end() && !verified.contains(binding->getKey())) {
      if (!visiting.insert(binding->getKey()).second)
        return emitError() << "cyclic SAC Module re-export for " << target;
      auto source = binding->getValue().getAs<DictionaryAttr>("source");
      auto name = binding->getValue().getAs<StringAttr>("name");
      binding = reexports.find(exportKey(moduleName(source), name.getValue()));
      if (binding == reexports.end() && source != owner)
        return emitError() << "SAC Module re-export does not reach its owning "
                              "provider: "
                           << target;
    }
    for (StringRef name : visiting)
      verified.insert(name);
  }
  return success();
}

bool ownerLess(DictionaryAttr left, DictionaryAttr right) {
  return ac::detail::compareClosedSourceStructure(left, right) < 0;
}

constexpr StringLiteral builtinModuleName = "pycircuit.__builtins__";

DictionaryAttr builtinOwner(OpBuilder &builder) {
  return builder.getDictionaryAttr({
      builder.getNamedAttr("package", builder.getStringAttr("pycircuit")),
      builder.getNamedAttr("path", builder.getStringAttr("__builtins__.py")),
  });
}

DictionaryAttr builtinOccurrence(OpBuilder &builder, FlatSymbolRefAttr symbol) {
  auto site = builder.getDictionaryAttr({
      builder.getNamedAttr("definition", symbol),
      builder.getNamedAttr("ast_path", builder.getArrayAttr({})),
  });
  return builder.getDictionaryAttr({
      builder.getNamedAttr("site", site),
      builder.getNamedAttr("expansion", builder.getArrayAttr({})),
  });
}

DictionaryAttr builtinLocation(OpBuilder &builder) {
  return builder.getDictionaryAttr({
      builder.getNamedAttr("path", builder.getStringAttr("__builtins__.py")),
      builder.getNamedAttr("line", builder.getI64IntegerAttr(1)),
      builder.getNamedAttr("column", builder.getI64IntegerAttr(1)),
      builder.getNamedAttr("end_line", builder.getI64IntegerAttr(1)),
      builder.getNamedAttr("end_column", builder.getI64IntegerAttr(1)),
  });
}

ac::StaticExprAttr builtinLiteral(OpBuilder &builder, uint64_t value,
                                  FlatSymbolRefAttr symbol) {
  llvm::APSInt integer(llvm::APInt(64, value), true);
  auto encoded = builder.getDictionaryAttr({
      builder.getNamedAttr("kind", builder.getStringAttr("integer")),
      builder.getNamedAttr("value",
                           ac::MathIntAttr::get(builder.getContext(), integer)),
  });
  return ac::StaticExprAttr::get(
      builder.getContext(),
      builder.getDictionaryAttr({
          builder.getNamedAttr("kind", builder.getStringAttr("literal")),
          builder.getNamedAttr("value", encoded),
          builder.getNamedAttr("origin", builtinOccurrence(builder, symbol)),
          builder.getNamedAttr("location", builtinLocation(builder)),
      }));
}

ac::StaticExprAttr builtinParameter(OpBuilder &builder, StringRef name,
                                    FlatSymbolRefAttr symbol) {
  auto reference = builder.getDictionaryAttr({
      builder.getNamedAttr("kind", builder.getStringAttr("parameter")),
      builder.getNamedAttr("owner", symbol),
      builder.getNamedAttr("name", builder.getStringAttr(name)),
  });
  return ac::StaticExprAttr::get(
      builder.getContext(),
      builder.getDictionaryAttr({
          builder.getNamedAttr("kind", builder.getStringAttr("reference")),
          builder.getNamedAttr("ref", reference),
          builder.getNamedAttr("origin", builtinOccurrence(builder, symbol)),
          builder.getNamedAttr("location", builtinLocation(builder)),
      }));
}

ac::StaticExprAttr builtinBinary(OpBuilder &builder, StringRef opcode,
                                 ac::StaticExprAttr lhs, ac::StaticExprAttr rhs,
                                 FlatSymbolRefAttr symbol) {
  return ac::StaticExprAttr::get(
      builder.getContext(),
      builder.getDictionaryAttr({
          builder.getNamedAttr("kind", builder.getStringAttr("binary")),
          builder.getNamedAttr("operator", builder.getStringAttr(opcode)),
          builder.getNamedAttr("lhs", lhs),
          builder.getNamedAttr("rhs", rhs),
          builder.getNamedAttr("origin", builtinOccurrence(builder, symbol)),
          builder.getNamedAttr("location", builtinLocation(builder)),
      }));
}

FailureOr<ac::ModuleImportOp>
createBuiltin(OpBuilder &builder, StringRef kind,
              ArrayRef<StringRef> parameterNames, ArrayRef<uint64_t> defaults,
              ArrayRef<std::pair<StringRef, Type>> inputs,
              ArrayRef<std::pair<StringRef, Type>> outputs,
              ArrayRef<SmallVector<unsigned>> dependencies,
              ac::detail::EmitError emitError, bool hasPayloadType,
              StringRef primitiveKind) {
  std::string spelling = (Twine(builtinModuleName) + "." + kind).str();
  auto symbol = FlatSymbolRefAttr::get(builder.getContext(), spelling);
  SmallVector<Attribute> parameters;
  for (auto [index, name] : llvm::enumerate(parameterNames))
    parameters.push_back(ac::getStaticParameterAttr(
        builder, name, index < defaults.size()
                           ? builtinLiteral(builder, defaults[index], symbol)
                           : ac::StaticExprAttr()));
  SmallVector<Type> inputTypes, outputTypes;
  SmallVector<Attribute> inputNames, outputNames;
  for (auto [name, type] : inputs) {
    inputTypes.push_back(type);
    inputNames.push_back(builder.getStringAttr(name));
  }
  for (auto [name, type] : outputs) {
    outputTypes.push_back(type);
    outputNames.push_back(builder.getStringAttr(name));
  }
  SmallVector<Attribute> summary;
  for (auto [ordinal, inputs] : llvm::enumerate(dependencies))
    summary.push_back(ac::getOutputDependencyAttr(builder, ordinal, inputs));

  OperationState state(builder.getUnknownLoc(),
                       ac::ModuleImportOp::getOperationName());
  state.addAttribute(SymbolTable::getSymbolAttrName(),
                     builder.getStringAttr(spelling));
  state.addAttribute("source_owner", builtinOwner(builder));
  state.addAttribute("parameters", builder.getArrayAttr(parameters));
  state.addAttribute("function_type", TypeAttr::get(builder.getFunctionType(
                                          inputTypes, outputTypes)));
  state.addAttribute("type_parameters",
                     hasPayloadType ? builder.getStrArrayAttr({"T"})
                                    : builder.getStrArrayAttr({}));
  state.addAttribute("input_names", builder.getArrayAttr(inputNames));
  state.addAttribute("output_names", builder.getArrayAttr(outputNames));
  state.addAttribute("dependency_summary", builder.getArrayAttr(summary));
  state.addAttribute("semantic_kind", builder.getStringAttr("hardware"));
  state.addAttribute("primitive_kind", builder.getStringAttr(primitiveKind));
  state.addAttribute("ac.declaration_role",
                     builder.getStringAttr("import_snapshot"));
  state.addAttribute("ac.origin", builtinOccurrence(builder, symbol));
  auto declaration = dyn_cast<ac::ModuleImportOp>(builder.create(state));
  if (!declaration || failed(declaration.verify()))
    return emitError() << "failed to construct canonical builtin " << kind;
  return declaration;
}

} // namespace

FailureOr<SourceHeaderRegistry>
SourceHeaderRegistry::create(ArrayRef<ModuleOp> headers,
                             ac::detail::EmitError emitError) {
  if (headers.empty())
    return emitError()
           << "empty source header registry requires an explicit MLIRContext";
  return create(headers.front()->getContext(), headers, emitError);
}

FailureOr<SourceHeaderRegistry>
SourceHeaderRegistry::create(MLIRContext *context, ArrayRef<ModuleOp> headers,
                             ac::detail::EmitError emitError, bool structured) {
  SourceHeaderRegistry registry;
  if (!context)
    return emitError() << "source header registry requires an MLIRContext";
  for (ModuleOp header : headers)
    if (header.getContext() != context)
      return emitError() << "source headers must share one MLIRContext";
  registry.builtinCatalog_ =
      OwningOpRef<ModuleOp>(ModuleOp::create(UnknownLoc::get(context)));
  OpBuilder builtinBuilder =
      OpBuilder::atBlockEnd((*registry.builtinCatalog_).getBody());
  auto addCatalogEntry =
      [&](StringRef kind, ArrayRef<StringRef> parameterNames,
          ArrayRef<uint64_t> defaults,
          ArrayRef<std::pair<StringRef, Type>> inputs,
          ArrayRef<std::pair<StringRef, Type>> outputs,
          ArrayRef<SmallVector<unsigned>> dependencies,
          bool hasPayloadType = true, StringRef primitiveKind = {}) -> LogicalResult {
    auto declaration =
        createBuiltin(builtinBuilder, kind, parameterNames, defaults, inputs,
                      outputs, dependencies, emitError, hasPayloadType,
                      primitiveKind.empty() ? kind : primitiveKind);
    if (failed(declaration))
      return failure();
    auto symbol = FlatSymbolRefAttr::get(context, (*declaration).getSymName());
    registry.authorities_.try_emplace(symbol, *declaration);
    registry.modules_.try_emplace(symbol, *declaration);
    registry.builtins_.try_emplace(kind, *declaration);
    return success();
  };
  auto symbolFor = [&](StringRef kind) {
    return FlatSymbolRefAttr::get(
        context, (Twine(builtinModuleName) + "." + kind).str());
  };
  auto literalWidth = [&](StringRef kind, uint64_t value) {
    return builtinLiteral(builtinBuilder, value, symbolFor(kind));
  };
  auto parameterWidth = [&](StringRef kind, StringRef name) {
    return builtinParameter(builtinBuilder, name, symbolFor(kind));
  };
  auto bits = [&](ac::StaticExprAttr width) -> Type {
    return ac::BitsType::get(context, width);
  };
  auto one = [&](StringRef kind) { return bits(literalWidth(kind, 1)); };
  auto dataType = [&](StringRef kind) -> Type {
    return ac::TypeParamType::get(context, symbolFor(kind),
                                  builtinBuilder.getStringAttr("T"));
  };

  for (StringRef kind : {"dff", "dffe"}) {
    SmallVector<std::pair<StringRef, Type>> inputs{{"clk", one(kind)},
                                                   {"rst", one(kind)}};
    if (kind == "dffe")
      inputs.push_back({"en", one(kind)});
    inputs.append({{"d", dataType(kind)}, {"init", dataType(kind)}});
    SmallVector<std::pair<StringRef, Type>> outputs{{"q", dataType(kind)}};
    SmallVector<SmallVector<unsigned>> dependencies(1);
    if (failed(addCatalogEntry(kind, {}, {}, inputs, outputs, dependencies)))
      return failure();
  }

  for (StringRef kind : {"fifo_local", "fifo_downstream_pop"}) {
    SmallVector<std::pair<StringRef, Type>> inputs{
        {"clk", one(kind)}, {"rst", one(kind)}, {"in_valid", one(kind)},
        {"in_data", dataType(kind)}, {"out_ready", one(kind)}};
    SmallVector<std::pair<StringRef, Type>> outputs{
        {"ready", one(kind)}, {"valid", one(kind)},
        {"data", dataType(kind)}, {"local_capacity", one(kind)}};
    SmallVector<SmallVector<unsigned>> dependencies(4);
    if (kind == "fifo_downstream_pop")
      dependencies[0].push_back(4);
    if (failed(addCatalogEntry(kind, {"DEPTH", "AVAILABILITY_LATENCY"},
                               {2, 1}, inputs, outputs, dependencies)))
      return failure();
  }

  {
    StringRef kind = "async_reg";
    SmallVector<std::pair<StringRef, Type>> inputs{
        {"source_clock", one(kind)}, {"target_clock", one(kind)},
        {"whole_reset", one(kind)}, {"input", one(kind)}};
    SmallVector<std::pair<StringRef, Type>> outputs{{"output", one(kind)}};
    SmallVector<SmallVector<unsigned>> dependencies(1);
    if (failed(addCatalogEntry(kind, {}, {}, inputs, outputs, dependencies,
                               false)))
      return failure();
  }
  for (StringRef kind : {"async_fifo", "async_fifo_independent_reset"}) {
    SmallVector<std::pair<StringRef, Type>> inputs{
        {"write_clock", one(kind)}, {"read_clock", one(kind)}};
    if (kind == "async_fifo")
      inputs.push_back({"whole_reset", one(kind)});
    else
      inputs.append({{"write_reset", one(kind)}, {"read_reset", one(kind)}});
    inputs.append({{"push_payload", dataType(kind)},
                   {"push_intent", one(kind)}, {"pop_intent", one(kind)}});
    SmallVector<std::pair<StringRef, Type>> outputs{
        {"head", dataType(kind)}, {"write_available", one(kind)},
        {"read_available", one(kind)}};
    SmallVector<SmallVector<unsigned>> dependencies(3);
    if (kind == "async_fifo_independent_reset")
      for (auto &dependency : dependencies)
        dependency = {2, 3};
    if (failed(addCatalogEntry(kind, {"DEPTH"}, {}, inputs, outputs,
                               dependencies, true, "async_fifo")))
      return failure();
  }

  auto addMemory = [&](StringRef kind, bool dualPort,
                       bool asynchronousRead) -> LogicalResult {
    Type data = dataType(kind);
    Type address = bits(parameterWidth(kind, "ADDR_WIDTH"));
    auto width = ac::StaticExprAttr::get(
        context,
        builtinBuilder.getDictionaryAttr(
            {builtinBuilder.getNamedAttr(
                 "kind", builtinBuilder.getStringAttr("type_width")),
             builtinBuilder.getNamedAttr("type", TypeAttr::get(data)),
             builtinBuilder.getNamedAttr(
                 "origin", builtinOccurrence(builtinBuilder, symbolFor(kind))),
             builtinBuilder.getNamedAttr("location",
                                         builtinLocation(builtinBuilder))}));
    auto eight = literalWidth(kind, 8);
    auto numerator =
        asynchronousRead
            ? width
            : builtinBinary(builtinBuilder, "add", width, literalWidth(kind, 7),
                            symbolFor(kind));
    Type strobe = bits(builtinBinary(builtinBuilder, "floordiv", numerator,
                                     eight, symbolFor(kind)));
    SmallVector<std::pair<StringRef, Type>> inputs{{"clk", one(kind)},
                                                   {"rst", one(kind)}};
    if (dualPort)
      inputs.append({{"ren0", one(kind)},
                     {"raddr0", address},
                     {"ren1", one(kind)},
                     {"raddr1", address}});
    else if (asynchronousRead)
      inputs.push_back({"raddr", address});
    else
      inputs.append({{"ren", one(kind)}, {"raddr", address}});
    inputs.append({{"wvalid", one(kind)},
                   {"waddr", address},
                   {"wdata", data},
                   {"wstrb", strobe}});
    SmallVector<std::pair<StringRef, Type>> outputs;
    if (dualPort)
      outputs.append({{"rdata0", data}, {"rdata1", data}});
    else
      outputs.push_back({"rdata", data});
    if (!asynchronousRead) {
      if (dualPort)
        outputs.append({{"rlive0", one(kind)}, {"rlive1", one(kind)}});
      else
        outputs.push_back({"rlive", one(kind)});
    }
    SmallVector<SmallVector<unsigned>> dependencies(outputs.size());
    if (asynchronousRead)
      dependencies[0].push_back(2);
    return addCatalogEntry(kind, {"ADDR_WIDTH", "DEPTH"}, {64, 1024}, inputs,
                           outputs, dependencies);
  };
  if (failed(addMemory("sync_mem", false, false)) ||
      failed(addMemory("sync_mem_dp", true, false)) ||
      failed(addMemory("byte_mem", false, true)))
    return failure();

  llvm::DenseMap<Attribute, ModuleOp> ownerHeaders;
  struct HeaderNamespace {
    ArrayAttr interfaces;
    ArrayAttr exports;
    ArrayAttr importBindings;
  };
  llvm::DenseMap<Operation *, HeaderNamespace> namespaces;
  llvm::StringMap<DictionaryAttr> moduleReexports;
  SmallVector<Operation *> snapshots;
  for (ModuleOp header : headers) {
    auto structure = structured
                         ? ac::verifyStructuredSourceInterfaceStructure(
                               header, emitError)
                         : ac::verifySourceInterfaceStructure(header, emitError);
    if (failed(structure))
      return failure();
    DictionaryAttr owner = structure->owner;
    if (!ownerHeaders.try_emplace(owner, header).second)
      return emitError() << "duplicate interface SourceOwner";
    std::string owningModule = moduleName(owner);
    if (!registry.moduleOwners_.try_emplace(owningModule, owner).second)
      return emitError() << "duplicate interface module owner '" << owningModule
                         << "'";
    for (const auto &entry : structure->moduleReexports)
      moduleReexports.try_emplace(exportKey(owningModule, entry.getKey()),
                                  entry.getValue());
    namespaces.try_emplace(
        header.getOperation(),
        HeaderNamespace{structure->interfaces, structure->exports,
                        structure->importBindings});
    registry.headers_.push_back(header);
  }

  for (ModuleOp header : registry.headers_) {
    auto interfaces = namespaces.lookup(header.getOperation()).interfaces;
    for (auto [index, rawOwner] : llvm::enumerate(interfaces)) {
      if (index == 0)
        continue;
      if (!ownerHeaders.contains(rawOwner))
        return emitError() << "source interface names a dependency without an "
                              "explicitly supplied header";
    }
  }

  for (ModuleOp header : registry.headers_) {
    DictionaryAttr owner =
        header->getAttrOfType<DictionaryAttr>("ac.source_owner");
    llvm::DenseSet<Attribute> visited;
    visited.insert(owner);
    SmallVector<DictionaryAttr> pending;
    auto declaredInterfaces = namespaces.lookup(header.getOperation()).interfaces;
    for (auto [index, rawOwner] : llvm::enumerate(declaredInterfaces))
      if (index != 0)
        pending.push_back(cast<DictionaryAttr>(rawOwner));
    for (size_t index = 0; index < pending.size(); ++index) {
      DictionaryAttr dependency = pending[index];
      if (!visited.insert(dependency).second)
        continue;
      ModuleOp dependencyHeader = ownerHeaders.lookup(dependency);
      auto dependencies =
          namespaces.lookup(dependencyHeader.getOperation()).interfaces;
      for (auto [dependencyIndex, rawDependency] :
           llvm::enumerate(dependencies))
        if (dependencyIndex != 0)
          pending.push_back(cast<DictionaryAttr>(rawDependency));
    }
    SmallVector<DictionaryAttr> sortedDependencies;
    for (Attribute dependency : visited)
      if (dependency != owner)
        sortedDependencies.push_back(cast<DictionaryAttr>(dependency));
    llvm::sort(sortedDependencies, ownerLess);
    SmallVector<Attribute> closure{owner};
    llvm::append_range(closure, sortedDependencies);
    ArrayAttr expectedClosure = ArrayAttr::get(header.getContext(), closure);
    if (declaredInterfaces != expectedClosure)
      return emitError() << "ac.interfaces must contain the complete sorted "
                            "dependency closure";
    registry.interfaceClosures_.try_emplace(moduleName(owner), expectedClosure);
  }

  for (ModuleOp header : registry.headers_) {
    for (Operation &operation : header.getBody()->getOperations()) {
      auto symbol = dyn_cast<SymbolOpInterface>(&operation);
      if (!symbol)
        return emitError() << "interface contains a non-symbol operation";
      StringRef name = symbolName(&operation);
      auto role = operation.getAttrOfType<StringAttr>("ac.declaration_role");
      FlatSymbolRefAttr flat =
          FlatSymbolRefAttr::get(header.getContext(), name);
      if (role.getValue() == "import_snapshot") {
        snapshots.push_back(&operation);
        continue;
      }
      if (registry.authorities_.contains(flat))
        return emitError() << "duplicate declaration authority " << flat;
      registry.authorities_.try_emplace(flat, &operation);
      if (auto alias = dyn_cast<ac::TypeAliasOp>(operation))
        registry.aliases_.try_emplace(flat, alias);
      else if (isa<ac::ConstantOp, ac::EnumOp>(operation))
        continue;
      else if (auto record = dyn_cast<ac::StructOp>(operation))
        registry.records_.try_emplace(flat, record);
      else if (auto helper = dyn_cast<func::FuncOp>(operation))
        registry.helpers_.try_emplace(flat, helper);
      else if (auto module = dyn_cast<ac::ModuleImportOp>(operation)) {
        if (module.getPrimitiveKindAttr())
          return emitError()
                 << "source interfaces cannot declare trusted primitive "
                    "metadata; use the canonical builtin catalog";
        registry.modules_.try_emplace(flat, module);
      } else if (isa<sac::ModuleImportOp>(operation))
        registry.structuredModules_.try_emplace(flat, &operation);
      else
        return emitError() << "interface contains an unsupported declaration";
    }
  }

  for (Operation *snapshot : snapshots) {
    auto owner = ac::detail::declarationSourceOwner(snapshot);
    if (auto module = dyn_cast<ac::ModuleImportOp>(snapshot)) {
      if (module.getPrimitiveKindAttr()) {
        if (!registry.isTrustedBuiltin(module))
          return emitError()
                 << "primitive snapshot differs from the canonical builtin "
                    "catalog";
        continue;
      }
    }
    auto authorityHeader = ownerHeaders.find(owner);
    if (authorityHeader == ownerHeaders.end())
      return emitError()
             << "import snapshot has no explicitly supplied owner header";
    auto name =
        snapshot->getAttrOfType<StringAttr>(SymbolTable::getSymbolAttrName());
    Operation *authority = nullptr;
    for (Operation &candidate :
         authorityHeader->second.getBody()->getOperations())
      if (symbolName(&candidate) == name.getValue() &&
          candidate.getAttrOfType<StringAttr>("ac.declaration_role")
                  .getValue() == "definition") {
        authority = &candidate;
        break;
      }
    FlatSymbolRefAttr flat =
        name ? FlatSymbolRefAttr::get(snapshot->getContext(), name.getValue())
             : FlatSymbolRefAttr();
    if (!authority || !flat || !registry.authorities_.contains(flat) ||
        registry.authorities_.lookup(flat) != authority)
      return emitError() << "import snapshot does not resolve to its explicit "
                            "owning declaration";
    if (auto helper = dyn_cast<func::FuncOp>(snapshot)) {
      if (!helper.isExternal() &&
          failed(detail::verifyHeaderHelper(helper, registry, emitError)))
        return emitError() << "invalid helper snapshot metadata";
    }
    if (!detail::sameDeclaration(authority, snapshot))
      return emitError()
             << "import snapshot differs from its owning header declaration";
  }

  auto resolver = [&](FlatSymbolRefAttr symbol) {
    return registry.resolveRecord(symbol);
  };
  for (auto &[symbol, alias] : registry.aliases_) {
    auto target = alias->getAttrOfType<DictionaryAttr>("target");
    if (!target || failed(ac::detail::verifyTypeResolved(
                       target, ac::detail::ExpectedTypeKind::Logical, resolver,
                       emitError)))
      return emitError() << "invalid type alias export " << symbol;
  }
  for (auto &[symbol, declaration] : registry.authorities_) {
    auto constant = dyn_cast<ac::ConstantOp>(declaration);
    if (!constant)
      continue;
    auto type = constant->getAttrOfType<DictionaryAttr>("type");
    auto value = constant->getAttrOfType<DictionaryAttr>("value");
    if (!type || !value ||
        failed(ac::detail::verifyStaticTypeStructure(type, emitError)) ||
        failed(ac::detail::verifyStaticValueMatchesType(
            value, type, ac::detail::ExpectedTypeKind::Static, resolver,
            emitError)))
      return emitError() << "invalid constant export " << symbol;
  }
  // Packed structs were checked by the current dialect verifier during
  // interface admission. Their exact {name, type} fields and nominal source
  // authority are retained above; no source constructor/helper is required.

  for (auto &[symbol, helper] : registry.helpers_)
    if (failed(detail::verifyHeaderHelper(helper, registry, emitError)))
      return emitError() << "invalid helper export " << symbol;

  // Record constructors retain their separate static contract, including
  // rejection of recursive constructor calls.
  llvm::DenseMap<Operation *, unsigned> constructorMarks, constructorHeights;
  uint64_t constructorWork = 0;
  std::function<LogicalResult(func::FuncOp, unsigned)> visitConstructor =
      [&](func::FuncOp helper, unsigned depth) -> LogicalResult {
    if (++constructorWork > 1024 * 1024 || depth > 128)
      return emitError() << "record constructor closure budget exceeded";
    unsigned mark = constructorMarks.lookup(helper);
    if (mark == 1)
      return emitError() << "recursive record constructor call graph";
    if (mark == 2)
      return success();
    constructorMarks[helper] = 1;
    unsigned height = 0;
    for (Operation &operation : helper.getBody().front()) {
      if (++constructorWork > 1024 * 1024)
        return emitError() << "record constructor closure budget exceeded";
      if (auto call = dyn_cast<func::CallOp>(operation)) {
        auto target = registry.lookupHelper(call.getCalleeAttr());
        auto kind = target ? target->getAttrOfType<StringAttr>("ac.helper_kind")
                           : StringAttr();
        if (!kind || kind.getValue() != "record_constructor")
          return emitError() << "record constructor calls a non-constructor";
        if (failed(visitConstructor(target, depth + 1)))
          return failure();
        height = std::max(height, constructorHeights.lookup(target) + 1);
      }
    }
    if (height > 128)
      return emitError() << "record constructor closure depth exceeded";
    constructorHeights[helper] = height;
    constructorMarks[helper] = 2;
    return success();
  };
  for (auto &[symbol, helper] : registry.helpers_)
    if (helper->getAttrOfType<StringAttr>("ac.helper_kind").getValue() ==
            "record_constructor" &&
        failed(visitConstructor(helper, 0)))
      return failure();

  SmallVector<func::FuncOp> valueHelpers;
  for (auto &[symbol, helper] : registry.helpers_)
    if (helper->getAttrOfType<StringAttr>("ac.helper_kind").getValue() == "value")
      valueHelpers.push_back(helper);
  if (failed(ac::verifySourceValueHelperClosure(
          valueHelpers, [&](FlatSymbolRefAttr symbol) {
            return registry.lookupHelper(symbol);
          })))
    return failure();

  for (ModuleOp header : registry.headers_) {
    DictionaryAttr owner =
        header->getAttrOfType<DictionaryAttr>("ac.source_owner");
    std::string module = moduleName(owner);
    auto exports = detail::readNamespaceExports(
        namespaces.lookup(header.getOperation()).exports, registry, emitError);
    if (failed(exports))
      return failure();
    for (const detail::NamespaceExportBinding &binding : *exports) {
      std::string key = exportKey(module, binding.name.getValue());
      if (!registry.exports_.try_emplace(key, binding.target).second)
        return emitError() << "duplicate namespace export '"
                           << binding.name.getValue() << "' in " << module;
    }
  }
  for (ModuleOp header : registry.headers_) {
    auto owner = header->getAttrOfType<DictionaryAttr>("ac.source_owner");
    if (failed(detail::verifyNamespaceImports(
            owner, namespaces.lookup(header.getOperation()).importBindings,
            registry, emitError)))
      return failure();
  }
  if (failed(verifyModuleReexports(moduleReexports, registry, emitError)))
    return failure();
  SmallVector<Operation *> moduleDeclarations;
  for (const auto &entry : registry.modules_)
    moduleDeclarations.push_back(entry.second);
  llvm::sort(moduleDeclarations, [](Operation *left, Operation *right) {
    return symbolName(left) < symbolName(right);
  });
  auto lookupModule = [&](FlatSymbolRefAttr symbol) -> Operation * {
    return registry.lookupDeclaration(symbol);
  };
  ac::SourceMethodSummariesAnalysis methodClosure(moduleDeclarations,
                                                 lookupModule);
  if (!methodClosure.isValid())
    return emitError() << "source Method interface closure is invalid";
  return registry;
}

FailureOr<ac::detail::ResolvedRecordView>
SourceHeaderRegistry::resolveRecord(FlatSymbolRefAttr symbol) const {
  auto found = records_.find(symbol);
  if (found == records_.end())
    return failure();
  ac::StructOp record = found->second;
  ac::detail::ResolvedRecordView view;
  view.symbol = symbol;
  for (Attribute rawField : record.getFields()) {
    auto field = dyn_cast<DictionaryAttr>(rawField);
    auto type = field ? field.getAs<DictionaryAttr>("type") : DictionaryAttr();
    if (!type)
      return failure();
    view.fieldLogicalTypes.push_back(type);
  }
  return view;
}

ac::TypeAliasOp
SourceHeaderRegistry::lookupAlias(FlatSymbolRefAttr symbol) const {
  auto found = aliases_.find(symbol);
  return found == aliases_.end() ? ac::TypeAliasOp() : found->second;
}

ac::StructOp
SourceHeaderRegistry::lookupRecord(FlatSymbolRefAttr symbol) const {
  auto found = records_.find(symbol);
  return found == records_.end() ? ac::StructOp() : found->second;
}

func::FuncOp
SourceHeaderRegistry::lookupHelper(FlatSymbolRefAttr symbol) const {
  auto found = helpers_.find(symbol);
  return found == helpers_.end() ? func::FuncOp() : found->second;
}

mlir::Operation *
SourceHeaderRegistry::lookupStructuredModule(mlir::FlatSymbolRefAttr symbol) const {
  auto found = structuredModules_.find(symbol);
  return found == structuredModules_.end() ? nullptr : found->second;
}

Operation *
SourceHeaderRegistry::lookupDeclaration(FlatSymbolRefAttr canonical) const {
  auto found = authorities_.find(canonical);
  return found == authorities_.end() ? nullptr : found->second;
}

ModuleInterfaceView
SourceHeaderRegistry::lookupModule(FlatSymbolRefAttr canonical) const {
  auto found = modules_.find(canonical);
  if (found == modules_.end())
    return {};
  ac::ModuleImportOp declaration = found->second;
  auto functionType =
      dyn_cast<FunctionType>(declaration.getFunctionTypeAttr().getValue());
  return {declaration,
          canonical,
          declaration.getSourceOwner(),
          declaration.getParameters(),
          functionType,
          declaration.getTypeParameters(),
          declaration.getInputNames(),
          declaration.getOutputNames(),
          declaration.getSemanticKindAttr(),
          declaration.getDependencySummaryAttr(),
          declaration.getTransactionSummaryAttr(),
          declaration.getPrimitiveKindAttr(),
          declaration->getAttrOfType<StringAttr>("ac.return_form"),
          declaration->getAttrOfType<ArrayAttr>("ac.parameters"),
          declaration->getAttrOfType<ArrayAttr>("ac.result_constraints"),
          declaration->getAttrOfType<DictionaryAttr>("ac.domain_inputs")};
}

ModuleInterfaceView SourceHeaderRegistry::lookupBuiltin(StringRef kind) const {
  auto found = builtins_.find(kind);
  if (found == builtins_.end())
    return {};
  ac::ModuleImportOp declaration = found->second;
  auto symbol = FlatSymbolRefAttr::get(declaration.getContext(),
                                       declaration.getSymName());
  auto functionType =
      dyn_cast<FunctionType>(declaration.getFunctionTypeAttr().getValue());
  return {declaration,
          symbol,
          declaration.getSourceOwner(),
          declaration.getParameters(),
          functionType,
          declaration.getTypeParameters(),
          declaration.getInputNames(),
          declaration.getOutputNames(),
          declaration.getSemanticKindAttr(),
          declaration.getDependencySummaryAttr(),
          declaration.getTransactionSummaryAttr(),
          declaration.getPrimitiveKindAttr(),
          declaration->getAttrOfType<StringAttr>("ac.return_form"),
          declaration->getAttrOfType<ArrayAttr>("ac.parameters"),
          declaration->getAttrOfType<ArrayAttr>("ac.result_constraints"),
          declaration->getAttrOfType<DictionaryAttr>("ac.domain_inputs")};
}

bool SourceHeaderRegistry::isTrustedBuiltin(
    ac::ModuleImportOp declaration) const {
  if (!declaration)
    return false;
  auto name = declaration.getSymName();
  if (!name.consume_front(builtinModuleName) || !name.consume_front("."))
    return false;
  auto found = builtins_.find(name);
  return found != builtins_.end() &&
         detail::sameDeclaration(found->second, declaration);
}

LogicalResult SourceHeaderRegistry::verifyModuleImport(
    ac::ModuleImportOp declaration, ac::detail::EmitError emitError) const {
  if (!declaration)
    return emitError() << "module import is missing";
  auto symbol = FlatSymbolRefAttr::get(declaration.getContext(),
                                       declaration.getSymName());
  if (declaration.getPrimitiveKindAttr()) {
    if (!isTrustedBuiltin(declaration))
      return emitError() << "primitive import is not the canonical catalog "
                            "declaration: "
                         << symbol;
    return success();
  }
  ModuleInterfaceView authority = lookupModule(symbol);
  if (!authority ||
      !detail::sameDeclaration(authority.declaration, declaration))
    return emitError() << "module import differs from its published authority: "
                       << symbol;
  return success();
}

DictionaryAttr SourceHeaderRegistry::ownerForModule(StringRef module) const {
  auto found = moduleOwners_.find(module);
  return found == moduleOwners_.end() ? DictionaryAttr() : found->second;
}

FlatSymbolRefAttr
SourceHeaderRegistry::lookupExport(StringRef module,
                                   StringRef sourceName) const {
  auto found = exports_.find(exportKey(module, sourceName));
  return found == exports_.end() ? FlatSymbolRefAttr() : found->second;
}

ArrayAttr SourceHeaderRegistry::interfacesForModule(StringRef module) const {
  auto found = interfaceClosures_.find(module);
  return found == interfaceClosures_.end() ? ArrayAttr() : found->second;
}

} // namespace acir::compiler
