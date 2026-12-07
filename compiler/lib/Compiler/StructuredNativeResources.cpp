#include "StructuredNativeResources.h"

#include "pycircuit/Dialect/ACIR/ACIROps.h"
#include "pycircuit/Dialect/ACIR/HardwareAnalysis.h"
#include "pycircuit/Dialect/GFIR/GFIROps.h"
#include "pycircuit/Dialect/SAC/SACOps.h"

#include "mlir/IR/Builders.h"
#include "mlir/IR/SymbolTable.h"
#include "llvm/ADT/APSInt.h"
#include "llvm/ADT/StringSwitch.h"
#include "llvm/ADT/Twine.h"
#include "llvm/Support/MathExtras.h"

#include <algorithm>
#include <limits>
#include <string>

using namespace mlir;

namespace acir::compiler {
namespace {

Operation *createCall(Location loc, FlatSymbolRefAttr receiver,
                      StringRef interface, ValueRange inputs,
                      TypeRange outputs) {
  Builder builder(loc.getContext());
  OperationState state(loc, gfir::CallOp::getOperationName());
  state.addAttribute("receiver", receiver);
  state.addAttribute("interface", builder.getStringAttr(interface));
  state.addOperands(inputs);
  state.addTypes(outputs);
  return Operation::create(state);
}

ac::BitsType bitsType(MLIRContext *context, uint64_t width) {
  return ac::BitsType::get(
      context, ac::MathIntAttr::get(context, llvm::APSInt::getUnsigned(width)));
}

FailureOr<StringRef> fifoInterface(sac::CallOp call) {
  auto interface = call.getInterfaceAttr();
  if (!interface)
    return call.emitOpError("queue access requires an interface");
  StringRef name = interface.getValue();
  StringRef native = llvm::StringSwitch<StringRef>(name)
                         .Case("status", "raw_status")
                         .Case("push", "in")
                         .Case("pop", "out")
                         .Case("peek", "view")
                         .Default({});
  if (native.empty())
    return call.emitOpError() << "unsupported Queue interface " << name;
  bool ordered = call->getParentOfType<sac::RuleOp>() ||
                 call->getParentOfType<sac::MethodOp>();
  if (name == "status" && ordered)
    return call.emitOpError("Queue status in an ordered body requires an admitted graph capture");
  if (name != "status" && !call->getParentOfType<sac::RuleOp>())
    return call.emitOpError() << "Queue " << name << " requires a Rule body";
  return native;
}

FailureOr<StringRef> memoryInterface(sac::CallOp call, sac::MemoryOp memory) {
  auto interface = call.getInterfaceAttr();
  if (!interface)
    return call.emitOpError("memory access requires an interface");
  if (!call->getParentOfType<sac::RuleOp>())
    return call.emitOpError("transaction Memory access requires a Rule body");
  StringRef name = interface.getValue();
  auto port = call.getPortAttr();
  auto kind = memory.getKind();
  if (kind == "byte_mem") {
    if (name == "write")
      return StringRef("write");
    return call.emitOpError("byte Memory needs an explicit combinational read address");
  }
  if (name == "request")
    return StringRef("request0");
  if (name == "write")
    return StringRef("write");
  if (name == "result") {
    int64_t index = port ? port.getInt() : 0;
    if (index == 0)
      return StringRef("result0");
    if (index == 1 && kind == "sync_mem_dp")
      return StringRef("result1");
    return call.emitOpError("Memory result references an undeclared read port");
  }
  return call.emitOpError() << "unsupported Memory interface " << name;
}

std::string nativeName(ModuleOp package, sac::ModuleOp module, StringAttr local) {
  std::string name =
      (Twine(module.getSymName()) + ".__sac_native_" + local.getValue()).str();
  if (!SymbolTable::lookupSymbolIn(package, name))
    return name;
  for (unsigned ordinal = 1;; ++ordinal) {
    auto candidate = (Twine(name) + "." + Twine(ordinal)).str();
    if (!SymbolTable::lookupSymbolIn(package, candidate))
      return candidate;
  }
}

} // namespace

FailureOr<SmallVector<Operation *>> materializeStructuredResource(
    Operation &source, ModuleOp package) {
  auto queue = dyn_cast<sac::QueueOp>(source);
  auto memory = dyn_cast<sac::MemoryOp>(source);
  auto module = source.getParentOfType<sac::ModuleOp>();
  if ((!queue && !memory) || !module)
    return source.emitOpError("expected a Queue or Memory declaration in a SAC Module");

  Builder builder(package.getContext());
  StringAttr name = queue ? queue.getSymNameAttr() : memory.getSymNameAttr();
  auto symbol = builder.getStringAttr(nativeName(package, module, name));
  OperationState primitive(source.getLoc(), gfir::PrimitiveOp::getOperationName());
  primitive.addAttribute("sym_name", symbol);
  primitive.addAttribute("version", builder.getI64IntegerAttr(1));
  primitive.addAttribute("native_kind", builder.getStringAttr(queue ? "fifo" : "memory"));
  primitive.addAttribute("element", queue ? queue.getElementAttr() : memory.getElementAttr());
  primitive.addAttribute("depth", queue ? queue.getDepthAttr() : memory.getDepthAttr());
  if (queue) {
    if (bool(queue.getInValid()) != bool(queue.getInData()))
      return queue.emitOpError("Queue raw input needs both valid and data");
    primitive.addAttribute("latency", queue.getLatencyAttr());
    primitive.addAttribute("ready_policy", queue.getPolicyAttr());
  } else {
    if (!isa<ac::BitsType>(memory.getElement()))
      return memory.emitOpError("transaction Memory requires Bits storage");
    primitive.addAttribute("kind", memory.getKindAttr());
    primitive.addAttribute("access", builder.getStringAttr("transaction"));
  }
  if (auto constraint = source.getAttr("ac.payload_constraint"))
    primitive.addAttribute("ac.payload_constraint", constraint);
  package.getBody()->push_back(Operation::create(primitive));

  OperationState instance(source.getLoc(), gfir::InstanceOp::getOperationName());
  instance.addAttribute("sym_name", name);
  instance.addAttribute("callee", FlatSymbolRefAttr::get(symbol));
  SmallVector<Operation *> result{Operation::create(instance)};
  auto ref = FlatSymbolRefAttr::get(name);
  auto flag = bitsType(package.getContext(), 1);
  if (queue && queue.getInValid())
    result.push_back(createCall(source.getLoc(), ref, "raw_in",
                                {queue.getInValid(), queue.getInData()}, {flag}));
  if (queue && queue.getOutReady())
    result.push_back(createCall(source.getLoc(), ref, "raw_out",
                                {queue.getOutReady()}, {flag, queue.getElement()}));
  return result;
}

FailureOr<SmallVector<Operation *>> materializeStructuredResourceCall(
    sac::CallOp call, Operation &resource, ModuleOp package) {
  auto queue = dyn_cast<sac::QueueOp>(resource);
  auto memory = dyn_cast<sac::MemoryOp>(resource);
  if (!queue && !memory)
    return call.emitOpError("expected a statically resolved Queue or Memory receiver");
  auto interface = queue ? fifoInterface(call) : memoryInterface(call, memory);
  if (failed(interface))
    return failure();
  auto name = queue ? queue.getSymNameAttr() : memory.getSymNameAttr();
  auto receiver = FlatSymbolRefAttr::get(name);
  SmallVector<Value> inputs(call.getInputs().begin(), call.getInputs().end());
  SmallVector<Operation *> result;

  if (memory && (*interface == "request0" || *interface == "write")) {
    // Transaction closure can leave the SAC resource in a detached module.
    // The selected nominal declarations already live in the GFIR package.
    ac::HardwareAnalysis hardware(package);
    if (inputs.empty())
      return call.emitOpError("Memory access is missing its address");
    auto addressWidth = hardware.getPackedWidth(inputs.front().getType(), {}, call);
    if (failed(addressWidth))
      return failure();
    auto depth = memory.getDepthAttr().getInt();
    if (depth <= 0 ||
        *addressWidth != std::max(1u, llvm::Log2_64_Ceil(uint64_t(depth))))
      return call.emitOpError("Memory address width must match its declared depth");
    if (*interface == "write") {
      auto width = hardware.getPackedWidth(memory.getElement(), {}, call);
      if (failed(width))
        return failure();
      uint64_t maskWidth = *width / 8 + (*width % 8 != 0);
      if (maskWidth == 0 || maskWidth > std::numeric_limits<unsigned>::max())
        return call.emitOpError("Memory payload requires a positive byte-lane mask width");
      if (inputs.size() == 2) {
        OperationState mask(call.getLoc(), ac::BitsConstantOp::getOperationName());
        mask.addTypes(bitsType(call.getContext(), maskWidth));
        mask.addAttribute("value", ac::MathIntAttr::get(
                                       call.getContext(),
                                       llvm::APSInt(llvm::APInt::getAllOnes(
                                                        unsigned(maskWidth)),
                                                    true)));
        auto *constant = Operation::create(mask);
        result.push_back(constant);
        inputs.push_back(constant->getResult(0));
      } else {
        if (inputs.size() != 3)
          return call.emitOpError("Memory write requires address, data and optional mask");
        auto supplied = hardware.getPackedWidth(inputs[2].getType(), {}, call);
        if (failed(supplied))
          return failure();
        if (*supplied != maskWidth)
          return call.emitOpError("Memory write mask must contain one bit per byte lane");
      }
    }
  }
  result.push_back(createCall(call.getLoc(), receiver, *interface,
                              inputs, call.getResultTypes()));
  return result;
}

} // namespace acir::compiler
