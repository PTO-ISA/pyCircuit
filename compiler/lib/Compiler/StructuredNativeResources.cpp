#include "StructuredNativeResources.h"

#include "pycircuit/Dialect/ACIR/ACIROps.h"
#include "pycircuit/Dialect/ACIR/HardwareAnalysis.h"
#include "pycircuit/Dialect/GFIR/GFIROps.h"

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

FailureOr<StringRef> fifoInterface(ac::SourceCallOp call, bool preserve) {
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
  bool ordered = call->getParentOfType<ac::SourceRuleOp>() ||
                 call->getParentOfType<ac::SourceMethodOp>();
  if (name == "status" && ordered)
    return call.emitOpError("Queue status in an ordered body requires an admitted graph capture");
  if (name != "status" && !call->getParentOfType<ac::SourceRuleOp>() &&
      !(preserve && call->getParentOfType<ac::SourceMethodOp>()))
    return call.emitOpError() << "Queue " << name << " requires a Rule body";
  return native;
}

FailureOr<StringRef> memoryInterface(ac::SourceCallOp call, ac::SourceMemoryOp memory,
                                     bool preserve) {
  auto interface = call.getInterfaceAttr();
  if (!interface)
    return call.emitOpError("memory access requires an interface");
  StringRef name = interface.getValue();
  if (memory.getAccessAttr()) {
    if (name != "raw" || call.getPortAttr() ||
        !isa<ac::SourceModuleOp>(call->getParentOp()))
      return call.emitOpError("raw Memory requires its Module graph pin binding");
    return name;
  }
  auto kind = memory.getKind();
  if (!call->getParentOfType<ac::SourceRuleOp>() &&
      !(preserve && kind == "sync_mem" && call->getParentOfType<ac::SourceMethodOp>()))
    return call.emitOpError("transaction Memory access requires a Rule body");
  auto port = call.getPortAttr();
  if (kind == "byte_mem") {
    if (name == "read" || name == "write")
      return name;
    return call.emitOpError("byte Memory requires read or write");
  }
  if (name == "write")
    return StringRef("write");
  if (name == "request" || name == "result") {
    int64_t index = port ? port.getInt() : 0;
    if (index == 0)
      return name == "request" ? StringRef("request0") : StringRef("result0");
    if (index == 1 && kind == "sync_mem_dp")
      return name == "request" ? StringRef("request1") : StringRef("result1");
    return call.emitOpError("Memory access references an undeclared read port");
  }
  return call.emitOpError() << "unsupported Memory interface " << name;
}

std::string nativeName(ModuleOp package, ac::SourceModuleOp module, StringAttr local) {
  std::string name =
      (Twine(module.getSymName()) + ".__acir_native_" + local.getValue()).str();
  if (!SymbolTable::lookupSymbolIn(package, name))
    return name;
  for (unsigned ordinal = 1;; ++ordinal) {
    auto candidate = (Twine(name) + "." + Twine(ordinal)).str();
    if (!SymbolTable::lookupSymbolIn(package, candidate))
      return candidate;
  }
}

} // namespace

FailureOr<OwningOpRef<ac::SourceModuleOp>>
prepareStructuredQueues(ac::SourceModuleOp source) {
  auto orderedStatus = [](ac::SourceCallOp call) {
    return call.getReceiver() && isa<ac::QueueType>(call.getReceiver().getType()) &&
           call.getInterfaceAttr() && call.getInterfaceAttr().getValue() == "status" &&
           !isa<ac::SourceModuleOp>(call->getParentOp());
  };
  bool endpoints = llvm::any_of(source.getFunctionType().getInputs(),
                                [](Type t) { return isa<ac::QueueType>(t); });
  if (!endpoints && !source.walk([&](ac::SourceCallOp call) {
        return orderedStatus(call) ? WalkResult::interrupt() : WalkResult::advance();
      }).wasInterrupted())
    return OwningOpRef<ac::SourceModuleOp>{};

  OwningOpRef<ac::SourceModuleOp> module(cast<ac::SourceModuleOp>(source->clone()));
  // A borrowed FIFO endpoint uses the ordinary local Queue call and
  // transaction analysis. Its single request slot owns no FIFO storage.
  // Capacity lives on the System allocation, never on the shared callee.
  if (endpoints) {
    Block &body = module->getBody().front();
    OpBuilder b = OpBuilder::atBlockBegin(&body);
    llvm::BitVector remove(body.getNumArguments());
    SmallVector<Attribute> names;
    for (BlockArgument arg : body.getArguments()) {
      auto name = module->getInputNames()[arg.getArgNumber()];
      auto queue = dyn_cast<ac::QueueType>(arg.getType());
      if (!queue) {
        names.push_back(name);
        continue;
      }
      OperationState state(arg.getLoc(), ac::SourceQueueOp::getOperationName());
      state.addTypes(queue);
      state.addAttribute("sym_name", name);
      state.addAttribute("element", TypeAttr::get(queue.getPayload()));
      state.addAttribute("depth", b.getI64IntegerAttr(1));
      state.addAttribute("latency", b.getI64IntegerAttr(1));
      state.addAttribute("policy", b.getStringAttr("local_occupancy"));
      state.addAttribute("operandSegmentSizes", b.getDenseI32ArrayAttr({0, 0, 0}));
      state.addAttribute("ac.async_endpoint", b.getUnitAttr());
      arg.replaceAllUsesWith(b.create(state)->getResult(0));
      remove.set(arg.getArgNumber());
    }
    body.eraseArguments(remove);
    module->setInputNamesAttr(b.getArrayAttr(names));
    module->setFunctionType(b.getFunctionType(body.getArgumentTypes(),
                                              source.getFunctionType().getResults()));
  }
  SmallVector<ac::SourceCallOp> inspections;
  module->walk([&](ac::SourceCallOp call) {
    if (orderedStatus(call))
      inspections.push_back(call);
  });
  DenseMap<Value, Operation *> statusCalls;
  DenseMap<std::pair<Operation *, Value>, unsigned> captures;
  for (auto call : inspections) {
    auto rule = call->getParentOfType<ac::SourceRuleOp>();
    auto method = call->getParentOfType<ac::SourceMethodOp>();
    Operation *owner = rule ? rule.getOperation() : method.getOperation();
    auto receiver = dyn_cast<BlockArgument>(call.getReceiver());
    if (!owner || !receiver || receiver.getOwner()->getParentOp() != owner)
      return call.emitOpError("Queue status must name a captured local allocation");
    unsigned explicitInputs = method ? method.getFunctionType().getNumInputs() : 0;
    if (receiver.getArgNumber() < explicitInputs ||
        receiver.getArgNumber() - explicitInputs >= owner->getNumOperands())
      return call.emitOpError("Queue status requires a static receiver");
    Value queue = owner->getOperand(receiver.getArgNumber() - explicitInputs);
    if (!queue.getDefiningOp<ac::SourceQueueOp>() || queue.getParentBlock() != &module->getBody().front())
      return call.emitOpError("Queue status requires a local allocation");
    auto [entry, inserted] = statusCalls.try_emplace(queue);
    if (inserted) {
      OpBuilder builder(queue.getDefiningOp());
      builder.setInsertionPointAfter(queue.getDefiningOp());
      auto *status = call->cloneWithoutRegions();
      status->setOperand(0, queue);
      builder.insert(status);
      entry->second = status;
    }
    Region *region = call->getParentRegion();
    while (region->getParentOp() != owner)
      region = region->getParentOp()->getParentRegion();
    for (auto [local, graph] : llvm::zip_equal(call.getOutputs(), entry->second->getResults())) {
      if (local.use_empty())
        continue;
      auto [captured, added] = captures.try_emplace(
          {owner, graph}, explicitInputs + owner->getNumOperands());
      if (added) {
        owner->insertOperands(owner->getNumOperands(), graph);
        for (Region &body : owner->getRegions())
          body.front().addArgument(graph.getType(), local.getLoc());
      }
      local.replaceAllUsesWith(region->front().getArgument(captured->second));
    }
    if (rule)
      rule.setFunctionType(FunctionType::get(rule.getContext(), rule.getCaptures().getTypes(),
                                             rule.getFunctionType().getResults()));
    call.erase();
  }
  return module;
}

FailureOr<SmallVector<Operation *>> materializeStructuredResource(
    Operation &source, ModuleOp package) {
  auto queue = dyn_cast<ac::SourceQueueOp>(source);
  auto memory = dyn_cast<ac::SourceMemoryOp>(source);
  auto module = source.getParentOfType<ac::SourceModuleOp>();
  if ((!queue && !memory) || !module)
    return source.emitOpError("expected a Queue or Memory declaration in a Source ACIR Module");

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
    if (!isa<ac::BitsType, ac::StructType, ac::EnumType>(memory.getElement()))
      return memory.emitOpError("transaction Memory requires Bits, Struct or Enum storage");
    primitive.addAttribute("kind", memory.getKindAttr());
    primitive.addAttribute(
        "access", memory.getAccessAttr() ? memory.getAccessAttr()
                                         : builder.getStringAttr("transaction"));
  }
  if (auto constraint = source.getAttr("ac.payload_constraint"))
    primitive.addAttribute("ac.payload_constraint", constraint);
  package.getBody()->push_back(Operation::create(primitive));

  OperationState instance(source.getLoc(), gfir::InstanceOp::getOperationName());
  instance.addAttribute("sym_name", name);
  if (source.hasAttr("ac.async_endpoint"))
    instance.addAttribute("ac.async_endpoint", builder.getUnitAttr());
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
    ac::SourceCallOp call, Operation &resource, ModuleOp package) {
  auto queue = dyn_cast<ac::SourceQueueOp>(resource);
  auto memory = dyn_cast<ac::SourceMemoryOp>(resource);
  if (!queue && !memory)
    return call.emitOpError("expected a statically resolved Queue or Memory receiver");
  bool preserve = package->hasAttr("gfir.hierarchy");
  auto interface = queue ? fifoInterface(call, preserve)
                         : memoryInterface(call, memory, preserve);
  if (failed(interface))
    return failure();
  auto name = queue ? queue.getSymNameAttr() : memory.getSymNameAttr();
  auto receiver = FlatSymbolRefAttr::get(name);
  SmallVector<Value> inputs(call.getInputs().begin(), call.getInputs().end());
  SmallVector<Operation *> result;

  if (memory && (interface->starts_with("request") || *interface == "read" ||
                 *interface == "write")) {
    // Transaction closure can leave the Source ACIR resource in a detached module.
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
