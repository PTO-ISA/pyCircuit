#include "Compiler/SourceLink.h"
#include "Compiler/StructuredLink.h"
#include "Dialect/ACIR/ACIRSourceContracts.h"
#include "Dialect/ACIR/HardwareSourceChecks.h"
#include "Compiler/AnchorArtifact.h"
#include "Compiler/ArtifactDigest.h"
#include "Compiler/SourceUnit.h"
#include "pycircuit/Dialect/ACIR/ACIRDialect.h"
#include "pycircuit/Dialect/ACIR/GFIRPackageValidation.h"
#include "pycircuit/Dialect/ACIR/HWIRPackageValidation.h"
#include "pycircuit/Dialect/GFIR/GFIRDialect.h"
#include "pycircuit/Dialect/GFIR/GFIROps.h"
#include "pycircuit/Dialect/GFIR/StructuredProgram.h"
#include "pycircuit/Dialect/SAC/SACDialect.h"
#include "pycircuit/Dialect/ACIR/HardwareAnalysis.h"

#include "mlir/Dialect/Arith/IR/Arith.h"
#include "mlir/Dialect/Func/IR/FuncOps.h"
#include "mlir/AsmParser/AsmParser.h"
#include "mlir/IR/Builders.h"
#include "mlir/IR/Verifier.h"
#include "mlir/Parser/Parser.h"
#include "llvm/ADT/SmallString.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/ADT/STLExtras.h"
#include "llvm/Support/FileSystem.h"
#include "llvm/Support/JSON.h"
#include "llvm/Support/MemoryBuffer.h"
#include "llvm/Support/Path.h"
#include "llvm/Support/raw_ostream.h"

#include <optional>
#include <filesystem>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace {

// Private machine-readable status consumed by _native_verify.py. The public
// pycircuit CLI still reports its normal exit code and publication diagnostic.
constexpr int kSourceUnitOwnerMismatchExitCode = 3;

struct Options {
  std::vector<std::string> bodies;
  std::vector<std::string> headers;
  std::optional<std::string> top;
  std::optional<std::string> parameters;
  std::optional<std::string> resetSemantics;
  std::optional<std::string> execution;
  std::optional<std::string> design;
  std::optional<std::string> ir;
  std::optional<std::string> fromAnchor;
  std::optional<std::string> target;
  std::optional<std::string> output;
  std::optional<std::string> glueOutput;
  std::optional<std::string> entryOwnerOutput;
  std::optional<std::string> unitOwnerOutput;
  std::optional<std::string> transactionInputOutput;
  std::optional<std::string> transactionOutputOutput;
  bool verifyOnly = false;
  bool requireFinal = false;
};

// Minimal strict JSON string escaping for the private report channels. The
// values come from verified declarations, so the control-character branch is
// defensive rather than expected.
std::string jsonString(llvm::StringRef value) {
  static const char *hexDigits = "0123456789abcdef";
  std::string result = "\"";
  for (char character : value) {
    unsigned char byte = static_cast<unsigned char>(character);
    if (character == '"') {
      result += "\\\"";
    } else if (character == '\\') {
      result += "\\\\";
    } else if (character == '\n') {
      result += "\\n";
    } else if (character == '\r') {
      result += "\\r";
    } else if (character == '\t') {
      result += "\\t";
    } else if (byte < 0x20) {
      result += "\\u00";
      result += hexDigits[(byte >> 4) & 0xF];
      result += hexDigits[byte & 0xF];
    } else {
      result += character;
    }
  }
  result += "\"";
  return result;
}

bool setOnce(std::optional<std::string> &slot, llvm::StringRef value,
             llvm::StringRef option) {
  if (slot) {
    llvm::errs() << "error: duplicate " << option << '\n';
    return false;
  }
  slot = value.str();
  return true;
}

bool parseOptions(int argc, char **argv, Options &options) {
  for (int i = 1; i < argc; ++i) {
    llvm::StringRef arg(argv[i]);
    if (arg != "--body" && arg != "--header" && arg != "--top" &&
        arg != "--parameters" && arg != "--reset-semantics" && arg != "--execution" &&
        arg != "--design" && arg != "--ir" && arg != "--from-anchor" &&
        arg != "--target" && arg != "--output" &&
        arg != "--glue-output" && arg != "--entry-owner-out" &&
        arg != "--unit-owner-out" && arg != "--transaction-input-out" &&
        arg != "--transaction-output-out" && arg != "--verify-only" &&
        arg != "--require-final") {
      llvm::errs() << "error: unknown option '" << arg << "'\n";
      return false;
    }
    if (arg == "--verify-only") {
      if (options.verifyOnly) {
        llvm::errs() << "error: duplicate --verify-only\n";
        return false;
      }
      options.verifyOnly = true;
      continue;
    }
    if (arg == "--require-final") {
      if (options.requireFinal) {
        llvm::errs() << "error: duplicate --require-final\n";
        return false;
      }
      options.requireFinal = true;
      continue;
    }
    if (++i == argc || llvm::StringRef(argv[i]).starts_with("--")) {
      llvm::errs() << "error: missing value for " << arg << '\n';
      return false;
    }
    llvm::StringRef value(argv[i]);
    if (arg == "--body")
      options.bodies.push_back(value.str());
    else if (arg == "--header")
      options.headers.push_back(value.str());
    else if (arg == "--top") {
      if (!setOnce(options.top, value, arg))
        return false;
    } else if (arg == "--parameters") {
      if (!setOnce(options.parameters, value, arg))
        return false;
    } else if (arg == "--reset-semantics") {
      if (!setOnce(options.resetSemantics, value, arg))
        return false;
    } else if (arg == "--execution") {
      if (!setOnce(options.execution, value, arg)) return false;
    } else if (arg == "--design") {
      if (!setOnce(options.design, value, arg))
        return false;
    } else if (arg == "--ir") {
      if (!setOnce(options.ir, value, arg))
        return false;
    } else if (arg == "--from-anchor") {
      if (!setOnce(options.fromAnchor, value, arg))
        return false;
    } else if (arg == "--target") {
      if (!setOnce(options.target, value, arg))
        return false;
    } else if (arg == "--output" && !setOnce(options.output, value, arg)) {
      return false;
    } else if (arg == "--glue-output" &&
               !setOnce(options.glueOutput, value, arg)) {
      return false;
    } else if (arg == "--entry-owner-out" &&
               !setOnce(options.entryOwnerOutput, value, arg)) {
      return false;
    } else if (arg == "--unit-owner-out" &&
               !setOnce(options.unitOwnerOutput, value, arg)) {
      return false;
    } else if (arg == "--transaction-input-out" &&
               !setOnce(options.transactionInputOutput, value, arg)) {
      return false;
    } else if (arg == "--transaction-output-out" &&
               !setOnce(options.transactionOutputOutput, value, arg)) {
      return false;
    }
  }

  if (options.requireFinal && (!options.verifyOnly || !options.design)) {
    llvm::errs() << "error: --require-final requires --verify-only with --design\n";
    return false;
  }

  const bool structured = options.ir && *options.ir == "structured";
  if (options.ir && *options.ir != "structured" && *options.ir != "acir") {
    llvm::errs() << "error: --ir must be acir or structured\n";
    return false;
  }
  if (structured) {
    if (options.fromAnchor || options.verifyOnly || options.design ||
        options.glueOutput ||
        options.entryOwnerOutput || options.unitOwnerOutput ||
        options.transactionInputOutput || options.transactionOutputOutput) {
      llvm::errs() << "error: --ir structured accepts only body/interface link "
                      "inputs, --top, --parameters, --reset-semantics, "
                      "--execution and --output\n";
      return false;
    }
    if (options.execution && *options.execution != "timing" &&
        *options.execution != "functional") {
      llvm::errs() << "error: --execution must be timing or functional\n";
      return false;
    }
    if (options.bodies.empty() || options.bodies.size() != options.headers.size() ||
        !options.top || !options.output ||
        (options.target && *options.target != "final")) {
      llvm::errs() << "error: structured link requires matching nonempty "
                      "--body/--header pairs, --top and --output; "
                      "--target may only be final\n";
      return false;
    }
    return true;
  }

  if (options.execution &&
      ((*options.execution != "timing" && *options.execution != "functional") ||
       options.verifyOnly || options.fromAnchor || options.design ||
       (options.target && *options.target != "final"))) {
    llvm::errs() << "error: --execution timing|functional requires source-unit final linking\n";
    return false;
  }
  if (options.fromAnchor) {
    if (!options.bodies.empty() || !options.headers.empty() || options.top ||
        options.parameters || options.resetSemantics || options.design ||
        options.glueOutput || options.unitOwnerOutput ||
        options.transactionInputOutput || options.transactionOutputOutput ||
        (options.verifyOnly ? options.target.has_value() || options.output.has_value()
                            : !options.target || *options.target != "final" || !options.output)) {
      llvm::errs() << "error: --from-anchor requires either --verify-only or "
                      "--target final --output, without source/rebinding options\n";
      return false;
    }
    return true;
  }

  if (options.transactionInputOutput.has_value() !=
      options.transactionOutputOutput.has_value()) {
    llvm::errs()
        << "error: --transaction-input-out and --transaction-output-out "
           "must be supplied together\n";
    return false;
  }
  if (options.resetSemantics && (options.verifyOnly || options.design ||
                                 (*options.resetSemantics != "strict" &&
                                  *options.resetSemantics != "if_one"))) {
    llvm::errs() << "error: --reset-semantics strict|if_one requires "
                    "source-unit link mode\n";
    return false;
  }
  if (options.parameters && (options.verifyOnly || options.design)) {
    llvm::errs() << "error: --parameters requires source-unit link mode\n";
    return false;
  }
  if (options.transactionInputOutput &&
      (options.verifyOnly || options.design ||
       *options.transactionInputOutput == "-" ||
       *options.transactionOutputOutput == "-")) {
    llvm::errs() << "error: transaction stage outputs require final link mode "
                    "and fresh ordinary file paths\n";
    return false;
  }

  if (options.verifyOnly) {
    const bool programShape = options.design.has_value();
    const bool unitShape = !options.bodies.empty() || !options.headers.empty();
    if (programShape == unitShape) {
      llvm::errs()
          << "error: --verify-only requires either --design or exactly "
             "one --body/--header pair\n";
      return false;
    }
    if (options.target || options.output || options.glueOutput || options.top) {
      llvm::errs() << "error: --verify-only takes no --target, --output, "
                      "--glue-output or --top\n";
      return false;
    }
    if (unitShape &&
        (options.bodies.size() != 1 || options.headers.size() != 1)) {
      llvm::errs()
          << "error: --verify-only verifies exactly one --body/--header "
             "pair\n";
      return false;
    }
    if (programShape && options.unitOwnerOutput) {
      llvm::errs() << "error: --unit-owner-out requires --verify-only with one "
                      "--body/--header pair\n";
      return false;
    }
    if (unitShape && options.entryOwnerOutput) {
      llvm::errs()
          << "error: --entry-owner-out reports a linked root owner and "
             "requires link or program verification\n";
      return false;
    }
    return true;
  }
  if (options.unitOwnerOutput) {
    llvm::errs() << "error: --unit-owner-out requires --verify-only with one "
                    "--body/--header pair\n";
    return false;
  }

  const bool hasLink = !options.bodies.empty() || !options.headers.empty() ||
                       options.top.has_value();
  const bool hasEmit = options.design.has_value();
  if (!options.target || !options.output || hasLink == hasEmit) {
    llvm::errs() << "error: select exactly one complete link or emit mode; "
                    "--target and --output are required\n";
    return false;
  }
  if (hasLink) {
    if (options.bodies.empty() ||
        options.bodies.size() != options.headers.size() || !options.top ||
        options.design || (*options.target != "final" && *options.target != "anchor")) {
      llvm::errs() << "error: link mode requires matching nonempty --body and "
                      "--header pairs, --top, and --target final or anchor\n";
      return false;
    }
  } else if (!options.bodies.empty() || !options.headers.empty() ||
             options.top ||
             (*options.target != "cpp" && *options.target != "verilog")) {
    llvm::errs() << "error: emit mode requires --design and --target cpp or "
                    "verilog\n";
    return false;
  }
  if (*options.target == "anchor" && options.transactionInputOutput) {
    llvm::errs() << "error: --target anchor does not publish final transaction diagnostics\n";
    return false;
  }
  if (options.entryOwnerOutput && !hasLink) {
    llvm::errs()
        << "error: --entry-owner-out reports the linked root owner and "
           "requires link mode\n";
    return false;
  }
  if (options.entryOwnerOutput &&
      *options.entryOwnerOutput == *options.output) {
    llvm::errs() << "error: --entry-owner-out must differ from --output\n";
    return false;
  }
  if (options.glueOutput &&
      (hasLink || !options.design || *options.target != "verilog")) {
    llvm::errs() << "error: --glue-output separates the Verilog runtime-glue "
                    "role and requires emit mode with --target verilog\n";
    return false;
  }
  if (options.glueOutput && *options.glueOutput == *options.output) {
    llvm::errs() << "error: --glue-output must differ from --output\n";
    return false;
  }
  return true;
}

mlir::OwningOpRef<mlir::ModuleOp> readModule(llvm::StringRef path,
                                             mlir::MLIRContext &context) {
  return mlir::parseSourceFile<mlir::ModuleOp>(path, &context);
}

bool jsonSpace(char value) {
  return value == ' ' || value == '\t' || value == '\r' || value == '\n';
}

// LLVM's JSON object representation discards duplicate keys. Inspect the same
// already validated buffer before using that representation, decoding key
// strings through LLVM so escaped spellings cannot hide a duplicate.
bool uniqueJSONKeys(llvm::StringRef text) {
  std::vector<std::set<std::string>> objects;
  for (size_t index = 0; index < text.size();) {
    char next = text[index++];
    if (next == '{') {
      objects.emplace_back();
    } else if (next == '}') {
      objects.pop_back();
    } else if (next == '"') {
      size_t start = index - 1;
      while (index < text.size()) {
        if (text[index] == '\\') {
          index += 2;
        } else if (text[index++] == '"') {
          break;
        }
      }
      size_t after = index;
      while (after < text.size() && jsonSpace(text[after]))
        ++after;
      if (after == text.size() || text[after] != ':')
        continue;
      auto decoded = llvm::json::parse(text.slice(start, index));
      if (!decoded) {
        llvm::errs() << "error: invalid parameter JSON key: "
                     << llvm::toString(decoded.takeError()) << '\n';
        return false;
      }
      auto key = decoded->getAsString();
      if (!key || objects.empty() ||
          !objects.back().insert(key->str()).second) {
        llvm::errs() << "error: duplicate parameter JSON key\n";
        return false;
      }
    }
  }
  return true;
}

bool canonicalInteger(llvm::StringRef value) {
  if (value == "0")
    return true;
  value.consume_front("-");
  return !value.empty() && value.front() >= '1' && value.front() <= '9' &&
         llvm::all_of(value, [](char digit) { return digit >= '0' && digit <= '9'; });
}

mlir::FailureOr<llvm::SmallVector<acir::compiler::SourceLinkParameterBinding>>
readParameterBindings(llvm::StringRef path) {
  auto input = llvm::MemoryBuffer::getFile(
      path, /*IsText=*/true, /*RequiresNullTerminator=*/true,
      /*IsVolatile=*/true);
  if (!input) {
    llvm::errs() << "error: cannot read parameter bindings '" << path
                 << "': " << input.getError().message() << '\n';
    return mlir::failure();
  }
  llvm::StringRef text = (*input)->getBuffer();
  auto parsed = llvm::json::parse(text);
  if (!parsed) {
    llvm::errs() << "error: invalid parameter bindings JSON: "
                 << llvm::toString(parsed.takeError()) << '\n';
    return mlir::failure();
  }
  if (!uniqueJSONKeys(text))
    return mlir::failure();
  auto array = parsed->getAsArray();
  if (!array) {
    llvm::errs() << "error: parameter bindings must be a JSON array\n";
    return mlir::failure();
  }
  llvm::SmallVector<acir::compiler::SourceLinkParameterBinding> bindings;
  std::set<std::string> names;
  for (const auto &entry : *array) {
    auto object = entry.getAsObject();
    auto name = object ? object->getString("name") : std::nullopt;
    auto value = object ? object->getString("value") : std::nullopt;
    if (!object || object->size() != 2 || !name || name->empty() || !value ||
        !canonicalInteger(*value) || !names.insert(name->str()).second) {
      llvm::errs() << "error: each parameter binding requires exactly a unique "
                      "nonempty name and a canonical signed decimal string value\n";
      return mlir::failure();
    }
    bindings.push_back({name->str(), value->str()});
  }
  return bindings;
}

// Render one verified source owner as the closed `{package, path}` object.
bool jsonOwnerObject(mlir::DictionaryAttr owner, std::string &out) {
  auto package = owner.getAs<mlir::StringAttr>("package");
  auto sourcePath = owner.getAs<mlir::StringAttr>("path");
  if (!package || !sourcePath)
    return false;
  out = "{\"package\":" + jsonString(package.getValue()) +
        ",\"path\":" + jsonString(sourcePath.getValue()) + "}";
  return true;
}

using StructuredSourceOwners = std::set<std::string>;

mlir::FailureOr<StructuredSourceOwners>
structuredSourceOwners(mlir::ModuleOp package,
                       acir::ac::detail::EmitError emitError) {
  auto sources = package->getAttrOfType<mlir::ArrayAttr>("ac.source_units");
  if (!sources)
    return emitError() << "structured design has no admitted source owners";
  StructuredSourceOwners owners;
  for (auto source : sources) {
    std::string owner;
    auto identity = mlir::dyn_cast<mlir::DictionaryAttr>(source);
    if (!identity || !jsonOwnerObject(identity, owner) ||
        !owners.insert(std::move(owner)).second)
      return emitError() << "structured design has an invalid or repeated source owner";
  }
  return owners;
}

bool writeReport(llvm::StringRef path, llvm::StringRef text) {
  int descriptor = -1;
  std::error_code error = llvm::sys::fs::openFileForWrite(
      path, descriptor, llvm::sys::fs::CD_CreateNew, llvm::sys::fs::OF_None);
  if (error) {
    llvm::errs() << "error: cannot create report '" << path
                 << "': " << error.message() << '\n';
    return false;
  }
  llvm::raw_fd_ostream output(descriptor, true);
  output << text;
  output.flush();
  if (output.has_error()) {
    llvm::errs() << "error: failed writing report '" << path << "'\n";
    output.close();
    llvm::sys::fs::remove(path);
    return false;
  }
  output.close();
  return true;
}

// Report the linked root's source owner and canonical definition so the driver
// publishes the program under the owner the linker actually selected instead of
// inferring it from module names.
bool formatEntryOwner(mlir::DictionaryAttr owner, llvm::StringRef definition,
                      std::string &text) {
  std::string source;
  if (!jsonOwnerObject(owner, source)) {
    llvm::errs() << "error: selected root source owner is not a package/path "
                    "pair\n";
    return false;
  }
  std::string canonical = "@\"" + definition.str() + "\"";
  text = "{\"source\":" + source + ",\"definition\":" + jsonString(canonical) +
         "}\n";
  return true;
}

bool writeEntryOwner(llvm::StringRef path, mlir::DictionaryAttr owner,
                     llvm::StringRef definition) {
  std::string text;
  return formatEntryOwner(owner, definition, text) && writeReport(path, text);
}

// Report both internal owners of a verified source unit so the caller can
// compare each against the receipt and the expected publication owner.
bool writeUnitOwners(llvm::StringRef path, mlir::DictionaryAttr body,
                     mlir::DictionaryAttr header) {
  std::string bodyOwner;
  std::string headerOwner;
  if (!jsonOwnerObject(body, bodyOwner) ||
      !jsonOwnerObject(header, headerOwner)) {
    llvm::errs() << "error: unit body or header owner is not a package/path "
                    "pair\n";
    return false;
  }
  std::string text =
      "{\"body\":" + bodyOwner + ",\"header\":" + headerOwner + "}\n";
  return writeReport(path, text);
}

bool publishNoClobber(llvm::StringRef path, llvm::StringRef contents) {
  int descriptor = -1;
  std::error_code error = llvm::sys::fs::openFileForWrite(
      path, descriptor, llvm::sys::fs::CD_CreateNew, llvm::sys::fs::OF_None);
  if (error) {
    llvm::errs() << "error: cannot create output '" << path
                 << "' without replacing an existing path: " << error.message()
                 << '\n';
    return false;
  }
  llvm::raw_fd_ostream output(descriptor, true);
  output << contents;
  output.flush();
  if (output.has_error()) {
    llvm::errs() << "error: failed writing output '" << path << "'\n";
    output.close();
    llvm::sys::fs::remove(path);
    return false;
  }
  output.close();
  if (output.has_error()) {
    llvm::errs() << "error: failed closing output '" << path << "'\n";
    llvm::sys::fs::remove(path);
    return false;
  }
  return true;
}

// The final artifact, owner report and optional stage snapshots belong to one
// successful invocation. Never overwrite an input/existing output, and roll
// back only files created here if any later creation/write fails.
bool publishNoClobberOutputs(
    llvm::ArrayRef<std::pair<llvm::StringRef, llvm::StringRef>> outputs) {
  std::set<std::string> normalizedPaths;
  for (auto [path, contents] : outputs) {
    llvm::SmallString<256> absolute(path);
    if (auto error = llvm::sys::fs::make_absolute(absolute)) {
      llvm::errs() << "error: invalid output path: " << error.message() << '\n';
      return false;
    }
    llvm::sys::path::remove_dots(absolute, true);
    if (!normalizedPaths.insert(absolute.str().str()).second) {
      llvm::errs() << "error: output paths must be distinct: " << path << '\n';
      return false;
    }
    llvm::sys::fs::file_status status;
    auto error = llvm::sys::fs::status(path, status, /*follow=*/false);
    if ((error && error != std::errc::no_such_file_or_directory) ||
        (!error && llvm::sys::fs::exists(status))) {
      llvm::errs() << "error: cannot create output '" << path
                   << "' without replacing an existing path\n";
      return false;
    }
  }
  llvm::SmallVector<llvm::StringRef> created;
  for (auto [path, contents] : outputs) {
    // Exclusive creation also catches aliases through parent symlinks that
    // lexical normalization cannot resolve before either file exists.
    if (!publishNoClobber(path, contents)) {
      for (llvm::StringRef previous : created)
        if (auto error = llvm::sys::fs::remove(previous))
          llvm::errs() << "error: failed to roll back output '" << previous
                       << "': " << error.message() << '\n';
      return false;
    }
    created.push_back(path);
  }
  return true;
}

mlir::LogicalResult runLink(const Options &options, mlir::MLIRContext &context,
                            std::string &result, std::string &entryOwner,
                            acir::compiler::SourceLinkStages &stages) {
  llvm::SmallVector<acir::compiler::SourceLinkParameterBinding> parameters;
  if (options.parameters) {
    auto parsed = readParameterBindings(*options.parameters);
    if (mlir::failed(parsed))
      return mlir::failure();
    parameters = std::move(*parsed);
  }
  llvm::SmallVector<mlir::OwningOpRef<mlir::ModuleOp>> ownedBodies;
  llvm::SmallVector<mlir::OwningOpRef<mlir::ModuleOp>> ownedHeaders;
  llvm::SmallVector<acir::compiler::SourceLinkUnit> units;
  llvm::SmallVector<acir::compiler::AnchorSourceProvenance> provenance;
  for (size_t i = 0; i < options.bodies.size(); ++i) {
    auto body = readModule(options.bodies[i], context);
    if (!body) {
      llvm::errs() << "error: cannot parse body file '" << options.bodies[i]
                   << "'\n";
      return mlir::failure();
    }
    auto header = readModule(options.headers[i], context);
    if (!header) {
      llvm::errs() << "error: cannot parse header file '" << options.headers[i]
                   << "'\n";
      return mlir::failure();
    }
    ownedBodies.push_back(std::move(body));
    ownedHeaders.push_back(std::move(header));
    units.push_back({*ownedBodies.back(), *ownedHeaders.back()});
    if (*options.target == "anchor") {
      llvm::sys::fs::file_status headerStatus;
      if (llvm::sys::fs::status(options.headers[i], headerStatus) ||
          headerStatus.getSize() > acir::compiler::AnchorFormatLimits::fileBytes) {
        llvm::errs() << "error: anchor interface exceeds format file limit\n";
        return mlir::failure();
      }
      auto originalBody = llvm::MemoryBuffer::getFile(options.bodies[i]);
      auto originalHeader = llvm::MemoryBuffer::getFile(options.headers[i]);
      if (!originalBody || !originalHeader) return mlir::failure();
      provenance.push_back({units.back(), acir::compiler::artifactSha256((*originalBody)->getBuffer()),
                            (*originalHeader)->getBuffer().str()});
    }
  }

  auto emitError = [&] {
    return mlir::emitError(mlir::UnknownLoc::get(&context));
  };
  auto program = acir::compiler::linkSourceUnits(
      units, *options.top, emitError,
      *options.target == "anchor" ? acir::compiler::SourceLinkTarget::Routed
                                  : acir::compiler::SourceLinkTarget::Hardware,
      options.transactionInputOutput ? &stages : nullptr, parameters,
      options.resetSemantics.value_or("strict"), options.execution.value_or(""));
  if (mlir::failed(program))
    return mlir::failure();
  auto root = llvm::dyn_cast_or_null<acir::ac::ModuleOp>(
      mlir::SymbolTable::lookupSymbolIn(**program, *options.top));
  if (*options.target == "final") {
    acir::ac::HardwareAnalysis analysis(**program);
    auto bindings = acir::ac::detail::resolveHardwareLogicalRootBindings(analysis);
    if (mlir::failed(bindings)) return mlir::failure();
    root = llvm::dyn_cast_or_null<acir::ac::ModuleOp>(bindings->owner);
  }
  if (!root)
    return emitError() << "linked package has no selected root";
  if (options.entryOwnerOutput &&
      !formatEntryOwner(root.getSourceOwner(), root.getSymName(), entryOwner))
    return mlir::failure();
  if (*options.target == "anchor") {
    std::error_code error;
    bool created = std::filesystem::create_directory(*options.output, error);
    if (error || !created) return emitError() << "anchor native output must be a fresh private directory";
    return acir::compiler::writeAnchorArtifacts(**program, provenance, *options.output, emitError);
  }
  llvm::raw_string_ostream output(result);
  (*program)->print(output, mlir::OpPrintingFlags().enableDebugInfo());
  output << '\n';
  return mlir::success();
}

mlir::LogicalResult runStructuredLink(const Options &options,
                                      mlir::MLIRContext &context,
                                      std::string &result,
                                      std::string &manifest) {
  llvm::SmallVector<mlir::OwningOpRef<mlir::ModuleOp>> ownedBodies;
  llvm::SmallVector<mlir::OwningOpRef<mlir::ModuleOp>> ownedHeaders;
  llvm::SmallVector<acir::compiler::StructuredLinkUnit> units;
  for (size_t i = 0; i < options.bodies.size(); ++i) {
    auto body = readModule(options.bodies[i], context);
    if (!body) {
      llvm::errs() << "error: cannot parse SAC body file '" << options.bodies[i]
                   << "'\n";
      return mlir::failure();
    }
    auto header = readModule(options.headers[i], context);
    if (!header) {
      llvm::errs() << "error: cannot parse SAC interface file '"
                   << options.headers[i] << "'\n";
      return mlir::failure();
    }
    ownedBodies.push_back(std::move(body));
    ownedHeaders.push_back(std::move(header));
    units.push_back({*ownedBodies.back(), *ownedHeaders.back()});
  }
  auto emitError = [&] {
    return mlir::emitError(mlir::UnknownLoc::get(&context));
  };
  mlir::NamedAttrList overrides;
  if (options.parameters) {
    auto parameters = readParameterBindings(*options.parameters);
    if (mlir::failed(parameters))
      return mlir::failure();
    for (const auto &binding : *parameters) {
      auto value = acir::ac::detail::parseMathIntAttr(&context, binding.value,
                                                     emitError);
      if (mlir::failed(value))
        return mlir::failure();
      overrides.set(binding.name, *value);
    }
  }
  auto program = acir::compiler::linkStructuredUnits(
      units, *options.top, emitError, options.resetSemantics.value_or("strict"),
      overrides.getDictionary(&context), options.execution.value_or(""));
  if (mlir::failed(program))
    return mlir::failure();
  if (options.execution) {
    auto model =
        (**program)->getAttrOfType<mlir::DictionaryAttr>("gfir.execution_model");
    auto profile = model ? model.getAs<mlir::StringAttr>("profile")
                         : mlir::StringAttr();
    if (!profile || (profile.getValue() != "clocked_fixedpoint_v1" &&
                     profile.getValue() != "request_response_v1"))
      return emitError() << "structured execution selection requires a checked model";
    (**program)->setAttr("gfir.execution_selection",
                         mlir::StringAttr::get(&context, *options.execution));
  }
  llvm::raw_string_ostream output(result);
  (*program)->print(output);
  output << '\n';
  output.flush();

  auto roots = (*program)->getOps<acir::gfir::RootOp>();
  if (!llvm::hasSingleElement(roots))
    return emitError() << "structured link did not produce exactly one root";
  std::string root = "@" + (*roots.begin()).getCalleeAttr().getValue().str();
  llvm::raw_string_ostream json(manifest);
  json << "{\"kind\":\"pycircuit-structured-gfir\",\"root\":"
       << jsonString(root) << ",\"design\":{\"path\":\"design.gfir.mlir\",\"sha256\":"
       << jsonString(acir::compiler::artifactSha256(result)) << "},\"sources\":[";
  auto owners = structuredSourceOwners(**program, emitError);
  if (mlir::failed(owners))
    return mlir::failure();
  llvm::interleaveComma(*owners, json, [&](const std::string &owner) {
    json << "{\"source\":" << owner << '}';
  });
  json << "]}\n";
  json.flush();
  return mlir::success();
}

bool publishStructuredDirectory(const Options &options, llvm::StringRef design,
                                llvm::StringRef manifest) {
  std::error_code error;
  if (!std::filesystem::create_directory(*options.output, error) || error) {
    llvm::errs() << "error: structured output must be a fresh directory: "
                 << (error ? error.message() : "path already exists") << '\n';
    return false;
  }
  llvm::SmallString<256> designPath(*options.output);
  llvm::SmallString<256> manifestPath(*options.output);
  llvm::sys::path::append(designPath, "design.gfir.mlir");
  llvm::sys::path::append(manifestPath, "gfir.json");
  llvm::SmallVector<std::pair<llvm::StringRef, llvm::StringRef>> outputs;
  outputs.emplace_back(designPath.str(), design);
  outputs.emplace_back(manifestPath.str(), manifest);
  if (publishNoClobberOutputs(outputs))
    return true;
  std::filesystem::remove(*options.output, error);
  return false;
}

mlir::LogicalResult runAnchor(const Options &options, mlir::MLIRContext &context,
                              std::string &result, std::string &entryOwner) {
  auto emitError = [&] { return mlir::emitError(mlir::UnknownLoc::get(&context)); };
  auto anchor = acir::compiler::loadVerifiedAnchor(*options.fromAnchor, context, emitError);
  if (mlir::failed(anchor)) return mlir::failure();
  auto definition = llvm::dyn_cast_or_null<mlir::FlatSymbolRefAttr>(
      mlir::parseAttribute(anchor->root, &context));
  if (!definition || (options.entryOwnerOutput &&
      !formatEntryOwner(anchor->sourceOwner, definition.getValue(), entryOwner))) return mlir::failure();
  if (options.verifyOnly)
    return options.entryOwnerOutput && !writeReport(*options.entryOwnerOutput, entryOwner)
               ? mlir::failure() : mlir::success();
  auto final = acir::compiler::refineVerifiedAnchor(*anchor, emitError);
  if (mlir::failed(final)) return mlir::failure();
  llvm::raw_string_ostream output(result);
  (*final)->print(output, mlir::OpPrintingFlags().enableDebugInfo()); output << '\n';
  return mlir::success();
}

struct StructuredManifestExpectation {
  std::string root;
  std::string designHash;
  StructuredSourceOwners owners;
};

mlir::FailureOr<StructuredManifestExpectation>
readStructuredManifest(llvm::StringRef directory,
                       acir::ac::detail::EmitError emitError) {
  std::error_code error;
  std::filesystem::path packagePath(directory.str());
  if (!std::filesystem::is_directory(
          std::filesystem::symlink_status(packagePath, error)) || error)
    return emitError() << "structured program must be a real directory";
  unsigned files = 0;
  for (std::filesystem::directory_iterator it(packagePath, error), end;
       !error && it != end; it.increment(error)) {
    auto name = it->path().filename();
    if ((name != "gfir.json" && name != "design.gfir.mlir") ||
        !std::filesystem::is_regular_file(it->symlink_status(error)) ||
        error)
      return emitError() << "structured program file set is not closed";
    ++files;
  }
  if (error || files != 2)
    return emitError() << "structured program file set is not closed";

  llvm::SmallString<256> path(directory);
  llvm::sys::path::append(path, "gfir.json");
  auto input = llvm::MemoryBuffer::getFile(path);
  if (!input)
    return emitError() << "structured design directory has no readable gfir.json";
  auto parsed = llvm::json::parse((*input)->getBuffer());
  if (!parsed)
    return emitError() << "structured gfir.json is invalid JSON: "
                       << llvm::toString(parsed.takeError());
  auto object = parsed->getAsObject();
  auto kind = object ? object->getString("kind") : std::nullopt;
  auto root = object ? object->getString("root") : std::nullopt;
  auto design = object ? object->getObject("design") : nullptr;
  auto sources = object ? object->getArray("sources") : nullptr;
  auto designPath = design ? design->getString("path") : std::nullopt;
  auto designHash = design ? design->getString("sha256") : std::nullopt;
  if (!object || kind != "pycircuit-structured-gfir" || !root ||
      root->empty() || designPath != "design.gfir.mlir" || !designHash || !sources)
    return emitError() << "structured gfir.json has an invalid root/design record";
  StructuredSourceOwners owners;
  for (const auto &entry : *sources) {
    auto row = entry.getAsObject();
    auto source = row ? row->getObject("source") : nullptr;
    auto package = source ? source->getString("package") : std::nullopt;
    auto path = source ? source->getString("path") : std::nullopt;
    if (!source || source->size() != 2 || !package || !path ||
        !owners.insert("{\"package\":" + jsonString(*package) +
                       ",\"path\":" + jsonString(*path) + "}").second)
      return emitError() << "structured gfir.json has an invalid or repeated source owner";
  }
  return StructuredManifestExpectation{root->str(), designHash->str(),
                                       std::move(owners)};
}

bool looksSacUnit(mlir::ModuleOp unit) {
  if (unit->hasAttr("sac.unit_kind") || unit->hasAttr("sac.stage"))
    return true;
  return llvm::any_of(unit.getBody()->getOperations(), [](mlir::Operation &op) {
    return op.getName().getStringRef().starts_with("sac.");
  });
}

bool looksStructuredPackage(mlir::ModuleOp package) {
  if (package->hasAttr("gfir.contract") || package->hasAttr("gfir.profile"))
    return true;
  return llvm::any_of(package.getBody()->getOperations(), [](mlir::Operation &op) {
    return mlir::isa<acir::gfir::ModuleOp, acir::gfir::RootOp>(op);
  });
}

// Read-only verification of an already published artifact: a linked program or
// a source unit body/header pair. It emits no hardware, takes no lock, and
// reuses the same native verifier the link and emit paths use, so "valid" means
// the shared verifier accepted the artifact rather than that Python guessed.
mlir::LogicalResult runVerify(const Options &options,
                              mlir::MLIRContext &context,
                              bool &sourceUnitOwnerMismatch) {
  sourceUnitOwnerMismatch = false;
  auto emitError = [&] {
    return mlir::emitError(mlir::UnknownLoc::get(&context));
  };
  if (options.design) {
    std::string artifactPath = *options.design;
    std::error_code filesystemError;
    const bool structuredDirectory =
        std::filesystem::is_directory(artifactPath, filesystemError);
    if (filesystemError)
      return emitError() << "cannot inspect design path: "
                         << filesystemError.message();
    if (options.requireFinal && structuredDirectory)
      return emitError() << "expected a final HWIR file";
    std::optional<StructuredManifestExpectation> manifest;
    if (structuredDirectory) {
      llvm::SmallString<256> path(artifactPath);
      llvm::sys::path::append(path, "design.gfir.mlir");
      artifactPath = path.str().str();
      auto parsed = readStructuredManifest(*options.design, emitError);
      if (mlir::failed(parsed))
        return mlir::failure();
      manifest = std::move(*parsed);
    }
    auto input = readModule(artifactPath, context);
    if (!input) {
      llvm::errs() << "error: cannot parse artifact '" << artifactPath << "'\n";
      return mlir::failure();
    }
    const bool structured = structuredDirectory || looksStructuredPackage(*input);
    if (options.requireFinal) {
      auto stage = (*input)->getAttrOfType<mlir::StringAttr>("ac.stage");
      if (structured || !stage || stage.getValue() != "final")
        return emitError() << "expected a final HWIR file with ac.stage=final";
    }
    if (structured) {
      auto root = acir::compiler::verifyStructuredPackage(*input, emitError);
      if (mlir::failed(root))
        return mlir::failure();
      if (manifest) {
        auto design = llvm::MemoryBuffer::getFile(artifactPath);
        if (!design)
          return emitError() << "cannot read structured design for hash verification";
        std::string actualHash =
            acir::compiler::artifactSha256((*design)->getBuffer());
        std::string actualRoot = "@" + root->getSymName().str();
        if (actualHash != manifest->designHash ||
            actualRoot != manifest->root)
          return emitError() << "structured design does not match gfir.json";
        auto owners = structuredSourceOwners(*input, emitError);
        if (mlir::failed(owners))
          return mlir::failure();
        if (*owners != manifest->owners)
          return emitError() << "structured source owners do not match gfir.json";
      }
      if (((*input)->hasAttr("gfir.execution_model") ||
           (*input)->hasAttr("gfir.execution_selection")) &&
          mlir::failed(acir::gfir::analyzeStructured(*input)))
        return mlir::failure();
      if (options.entryOwnerOutput &&
          !writeEntryOwner(*options.entryOwnerOutput, root->getSourceOwner(),
                           root->getSymName()))
        return mlir::failure();
      return mlir::success();
    }
    if (mlir::failed(mlir::verify(*input)))
      return emitError() << "artifact failed native verification";
    if (mlir::failed(acir::ac::verifyHardwarePackage(*input)))
      return mlir::failure();
    acir::ac::HardwareAnalysis hardware(*input);
    auto logical = acir::ac::detail::resolveHardwareLogicalRootBindings(hardware);
    if (mlir::failed(logical)) return mlir::failure();
    auto root = llvm::dyn_cast_or_null<acir::ac::ModuleOp>(logical->owner);
    if (!root)
      return emitError() << "verified artifact has no selected module";
    if (options.entryOwnerOutput &&
        !writeEntryOwner(*options.entryOwnerOutput, root.getSourceOwner(),
                         root.getSymName()))
      return mlir::failure();
    return mlir::success();
  }

  auto body = readModule(options.bodies.front(), context);
  if (!body) {
    llvm::errs() << "error: cannot parse body file '" << options.bodies.front()
                 << "'\n";
    return mlir::failure();
  }
  auto header = readModule(options.headers.front(), context);
  if (!header) {
    llvm::errs() << "error: cannot parse header file '"
                 << options.headers.front() << "'\n";
    return mlir::failure();
  }
  if (looksSacUnit(*body) || looksSacUnit(*header)) {
    if (mlir::failed(acir::compiler::verifyStructuredSourceUnit(
            *body, *header, emitError)))
      return mlir::failure();
    if (options.unitOwnerOutput) {
      auto bodyOwner =
          (*body)->getAttrOfType<mlir::DictionaryAttr>("ac.source_owner");
      auto headerOwner =
          (*header)->getAttrOfType<mlir::DictionaryAttr>("ac.source_owner");
      if (!bodyOwner || !headerOwner)
        return emitError() << "SAC body or interface records no source owner";
      if (!writeUnitOwners(*options.unitOwnerOutput, bodyOwner, headerOwner))
        return mlir::failure();
    }
    return mlir::success();
  }

  auto kind = (*body)->getAttrOfType<mlir::StringAttr>("ac.unit_kind");
  auto stage = (*body)->getAttrOfType<mlir::StringAttr>("ac.stage");
  if (!kind ||
      (kind.getValue() != "implementation" &&
       kind.getValue() != "declarations") ||
      !stage || stage.getValue() != "source")
    return emitError() << "unit body stage/unit_kind is invalid";
  if (mlir::failed(acir::compiler::verifyIntrinsicSourceUnitOwnerPair(
          *body, *header, sourceUnitOwnerMismatch, emitError)))
    return emitError() << "unit body/interface owner preflight failed";
  if (mlir::failed(mlir::verify(*body)))
    return emitError() << "unit body failed native verification";
  if (mlir::failed(mlir::verify(*header)))
    return emitError() << "unit header failed native verification";
  if (mlir::failed(acir::compiler::verifyIntrinsicSourceUnitPair(*body, *header,
                                                                 emitError)))
    return emitError() << "unit body/interface integrity verification failed";
  if (options.unitOwnerOutput) {
    auto bodyOwner =
        (*body)->getAttrOfType<mlir::DictionaryAttr>("ac.source_owner");
    auto headerOwner =
        (*header)->getAttrOfType<mlir::DictionaryAttr>("ac.source_owner");
    if (!bodyOwner || !headerOwner)
      return emitError() << "unit body or header records no source owner";
    if (!writeUnitOwners(*options.unitOwnerOutput, bodyOwner, headerOwner))
      return mlir::failure();
  }
  return mlir::success();
}

} // namespace

int main(int argc, char **argv) {
  Options options;
  if (!parseOptions(argc, argv, options))
    return 2;

  mlir::DialectRegistry dialects;
  dialects.insert<acir::ac::ACIRDialect, acir::gfir::GFIRDialect,
                  acir::sac::SACDialect, mlir::arith::ArithDialect,
                  mlir::func::FuncDialect>();
  mlir::MLIRContext context(dialects);
  context.loadAllAvailableDialects();

  std::string result;
  std::string glueResult;
  std::string structuredManifest;
  std::string entryOwner;
  acir::compiler::SourceLinkStages stages;
  bool sourceUnitOwnerMismatch = false;
  mlir::LogicalResult status =
      options.ir && *options.ir == "structured"
          ? runStructuredLink(options, context, result, structuredManifest)
          : options.fromAnchor
                ? runAnchor(options, context, result, entryOwner)
                : options.verifyOnly
                      ? runVerify(options, context, sourceUnitOwnerMismatch)
                      : runLink(options, context, result, entryOwner, stages);
  if (mlir::failed(status) && sourceUnitOwnerMismatch)
    return kSourceUnitOwnerMismatchExitCode;
  if (mlir::failed(status))
    return 1;
  if (options.verifyOnly)
    return 0;
  if (options.ir && *options.ir == "structured")
    return publishStructuredDirectory(options, result, structuredManifest) ? 0 : 1;
  llvm::SmallVector<std::pair<llvm::StringRef, llvm::StringRef>> outputs;
  if (!options.target || *options.target != "anchor")
    outputs.emplace_back(*options.output, result);
  if (options.glueOutput)
    outputs.emplace_back(*options.glueOutput, glueResult);
  if (options.entryOwnerOutput)
    outputs.emplace_back(*options.entryOwnerOutput, entryOwner);
  if (options.transactionInputOutput) {
    outputs.emplace_back(*options.transactionInputOutput,
                         stages.beforeTransactions);
    outputs.emplace_back(*options.transactionOutputOutput,
                         stages.afterTransactions);
  }
  return publishNoClobberOutputs(outputs) ? 0 : 1;
}
