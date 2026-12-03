#ifndef ACIR_DIALECT_GFIR_GFIROPS_TD
#define ACIR_DIALECT_GFIR_GFIROPS_TD

include "pycircuit/Dialect/GFIR/GFIRDialect.td"
include "pycircuit/Dialect/ACIR/ACIRTypes.td"
include "pycircuit/Interfaces/LogicalStateInterfaces.td"
include "mlir/IR/OpBase.td"
include "mlir/IR/RegionKindInterface.td"
include "mlir/IR/SymbolInterfaces.td"
include "mlir/Interfaces/SideEffectInterfaces.td"

class GFIR_Op<string mnemonic, list<Trait> traits = []>
    : Op<GFIR_Dialect, mnemonic, traits>;

// GFIR owns exactly these two routed logical-state operations. The native
// verifier proves local structure and placement only; publication,
// refinement and execution additionally require the staged package
// pipeline's bound checks (B1-boundary.md). State effects are never Pure.
def GFIR_StateOp : GFIR_Op<"state", [
    DeclareOpInterfaceMethods<MemoryEffectsOpInterface>,
    LogicalStateOpInterface,
    NativeOpTrait<"acir::LogicalStateContractTrait">]> {
  let summary = "Declare one routed logical state and its old-Q value";
  let description = [{
    The routed replacement of one authenticated source ac.state declaration,
    carrying that declaration's exact clock/reset/initial operands, one Q
    result, instance_name, occurrence and optional ac.payload_constraint.
    Source authentication proves the exact cross-operation correspondence
    before publication; parsing or a native local verifier alone never
    authorizes refinement or emission.
  }];
  let arguments = (ins Variadic<ACIR_HardwareType>:$values, StrAttr:$instance_name,
      DictionaryAttr:$occurrence);
  let results = (outs ACIR_HardwareType:$q);
  let hasVerifier = 1;
  let extraClassDeclaration = [{
    ::mlir::Value getStateOperand(unsigned segment) {
      auto sizes = (*this)->getAttrOfType<::mlir::DenseI32ArrayAttr>("operandSegmentSizes");
      if (!sizes) return segment < getNumOperands() ? getOperand(segment) : ::mlir::Value();
      if (sizes.size() != 4 || segment >= 4 || sizes[segment] != 1) return {};
      unsigned index = 0;
      for (unsigned i = 0; i < segment; ++i) {
        if (sizes[i] < 0 || sizes[i] > 1) return {};
        index += sizes[i];
      }
      return index < getNumOperands() ? getOperand(index) : ::mlir::Value();
    }
    ::mlir::Value getClk() { return getStateOperand(0); }
    ::mlir::Value getRst() { return getStateOperand(1); }
    ::mlir::Value getInitial() { return getStateOperand(2); }
    ::mlir::Value getResetValue() {
      return (*this)->hasAttr("operandSegmentSizes") ? getStateOperand(3) : ::mlir::Value();
    }
    ::mlir::DictionaryAttr getPayloadConstraint() {
      return (*this)->getAttrOfType<::mlir::DictionaryAttr>(
          "ac.payload_constraint");
    }
    ::mlir::Value getStateClock() { return getClk(); }
    ::mlir::Value getStateReset() { return getRst(); }
    ::mlir::Value getStateInitial() { return getInitial(); }
    ::mlir::Value getStateQ() { return getQ(); }
    ::mlir::StringAttr getStateInstanceName() {
      return (*this)->getAttrOfType<::mlir::StringAttr>("instance_name");
    }
    ::mlir::DictionaryAttr getStateOccurrence() {
      return (*this)->getAttrOfType<::mlir::DictionaryAttr>("occurrence");
    }
    ::mlir::DictionaryAttr getStatePayloadConstraint() {
      return getPayloadConstraint();
    }
  }];
}

def GFIR_StateUpdateOp : GFIR_Op<"state.update", [
    DeclareOpInterfaceMethods<MemoryEffectsOpInterface>,
    LogicalStateUpdateOpInterface,
    NativeOpTrait<"acir::LogicalStateContractTrait">]> {
  let summary = "Bind one routed logical state's candidate and write intent";
  let description = [{
    A declarative binding in the owning module graph of a routed package.
    state is the direct old-Q result of one same-block gfir.state
    declaration; candidate has exactly that payload type and intent resolves
    to one bit. Every routed logical state has exactly one update. This
    operation has no attributes, results or regions and is not a Work-time
    state mutation. False intent holds old Q; commit, reset and failure
    retain the package's verified transaction semantics. Hardware refinement
    removes the logical declaration and update together before final
    verification and emission.
  }];
  let arguments = (ins ACIR_HardwareType:$state,
      ACIR_HardwareType:$candidate, ACIR_BitsType:$intent);
  let hasVerifier = 1;
  let extraClassDeclaration = [{
    ::mlir::Value getUpdatedStateQ() { return getState(); }
    ::mlir::Value getStateCandidate() { return getCandidate(); }
    ::mlir::Value getStateWriteIntent() { return getIntent(); }
  }];
}

// ---------------------------------------------------------------------------
// Structured package operations (Structured GFIR). These coexist with the two
// routed state operations above inside the same dialect; packages select one
// vocabulary through their top-level attributes (structured: gfir.contract +
// gfir.profile; routed: ac.stage = "routed"). The local verifiers below prove
// types, region shapes, names and placement only. Package-wide admission
// (resolving receivers and callees across the closure, acyclic call graphs,
// static evaluation order) belongs to the structured analysis, never to
// parsing or these verifiers. Handles are plain SSA values of the existing
// !ac.* reference types: state, queue, memory and child module instances are
// captured, aliased and passed like any other value.
// ---------------------------------------------------------------------------

// Ordered bodies: rule and method bodies, plus the nested regions they may
// contain. A module graph itself is a value owner, not an ordered body.
def GFIR_IfOp : GFIR_Op<"if", [SingleBlock, RecursiveMemoryEffects]> {
  let summary = "Select ordered values and transaction candidates";
  let arguments = (ins ACIR_BitsType:$predicate);
  let results = (outs Variadic<AnyType>:$results);
  let regions = (region AnyRegion:$thenBody, AnyRegion:$elseBody);
  let hasCustomAssemblyFormat = 1;
  let hasVerifier = 1;
  let hasRegionVerifier = 1;
}

def GFIR_ModuleOp : GFIR_Op<"module", [
    Symbol, SingleBlock,
    RegionKindInterface, HasOnlyGraphRegion]> {
  let summary = "Define one structured module of the closed package";
  let description = [{
    The function_type owns the ordered input and output types. Body arguments
    bind the inputs and the final gfir.yield connects the outputs. Instance
    parameters are the module_ref-typed inputs; they arrive as ordinary
    operands on gfir.instance. Structured packages keep the whole instance
    tree, methods, rules and bounded loops explicit; the static evaluation
    order is derived downstream, never encoded here.
  }];
  let arguments = (ins StrAttr:$sym_name,
      TypeAttrOf<FunctionType>:$function_type, DictionaryAttr:$source_owner,
      StrArrayAttr:$input_names, StrArrayAttr:$output_names,
      OptionalAttr<StrArrayAttr>:$domains);
  let regions = (region AnyRegion:$body);
  let hasCustomAssemblyFormat = 1;
  let hasVerifier = 1;
  let hasRegionVerifier = 1;
}

def GFIR_VarOp : GFIR_Op<"var", [
    DeclareOpInterfaceMethods<MemoryEffectsOpInterface>]> {
  let summary = "Declare persistent state and yield its handle";
  let description = [{
    One committed state cell of the owning module. The handle result carries
    the resource identity (!ac.state<T>) without payload bits; reads and
    writes consume and update the handle like any SSA value.
  }];
  let arguments = (ins SymbolNameAttr:$sym_name, ACIR_HardwareType:$initial);
  let results = (outs ACIR_StateType:$handle);
  let hasCustomAssemblyFormat = 1;
  let hasVerifier = 1;
}

def GFIR_QueueOp : GFIR_Op<"queue", [
    DeclareOpInterfaceMethods<MemoryEffectsOpInterface>,
    AttrSizedOperandSegments]> {
  let summary = "Declare a FIFO queue resource and yield its handle";
  let description = [{
    One FIFO owned by the declaring module. in(...) binds the input side to
    module inputs (in_valid, in_data); out(...) binds the output-side ready to
    a module input. Unbound sides are driven by push / pop inside transactions.
  }];
  let arguments = (ins SymbolNameAttr:$sym_name, TypeAttr:$element,
      I64Attr:$depth, I64Attr:$latency, StrAttr:$policy,
      Optional<ACIR_BitsType>:$in_valid, Optional<AnyType>:$in_data,
      Optional<ACIR_BitsType>:$out_ready);
  let results = (outs ACIR_QueueType:$handle);
  let hasCustomAssemblyFormat = 1;
  let hasVerifier = 1;
}

def GFIR_MemoryOp : GFIR_Op<"memory", [
    DeclareOpInterfaceMethods<MemoryEffectsOpInterface>]> {
  let summary = "Declare a storage memory resource and yield its handle";
  let arguments = (ins SymbolNameAttr:$sym_name, TypeAttr:$element,
      StrAttr:$kind, I64Attr:$depth);
  let results = (outs ACIR_PrimitiveType:$handle);
  let hasCustomAssemblyFormat = 1;
  let hasVerifier = 1;
}

def GFIR_InstanceOp : GFIR_Op<"instance"> {
  let summary = "Declare a child module instance and yield its handle";
  let description = [{
    One static child instance. The operands supply the callee's declared
    module_ref-typed instance parameters in declaration order; the handle
    result is the callee-typed module reference used by gfir.call.
  }];
  let arguments = (ins SymbolNameAttr:$sym_name, FlatSymbolRefAttr:$callee,
      OptionalAttr<DictionaryAttr>:$domains, Variadic<AnyType>:$params);
  let results = (outs ACIR_ModuleRefType:$handle);
  let hasCustomAssemblyFormat = 1;
  let hasVerifier = 1;
}

def GFIR_CallOp : GFIR_Op<"call", [
    DeclareOpInterfaceMethods<MemoryEffectsOpInterface>, AttrSizedOperandSegments]> {
  let summary = "Invoke a method, evaluate a child module or access a resource";
  let description = [{
    One operation for the four call shapes: a self method call
    (`self["m"](...)`), a captured or instance receiver method call
    (`%recv["m"](...)`), a child module evaluation (`%inst(...)`), and a
    resource access (`%queue["push"](...)`, `%memory["request"](...)`, ...).
    `self` and `receiver` are mutually exclusive. `port` selects the read
    port of a dual-ported memory and is invalid on every other shape.
  }];
  let arguments = (ins Optional<AnyType>:$receiver, UnitAttr:$self,
      OptionalAttr<StrAttr>:$interface, OptionalAttr<I64Attr>:$port,
      TypeAttrOf<FunctionType>:$function_type, Variadic<AnyType>:$inputs);
  let results = (outs Variadic<AnyType>:$outputs);
  let hasCustomAssemblyFormat = 1;
  let hasVerifier = 1;
}

def GFIR_ResultOp : GFIR_Op<"result"> {
  let summary = "Refer to a result of this module's Rule for this cycle";
  let arguments = (ins FlatSymbolRefAttr:$rule, I64Attr:$ordinal);
  let results = (outs AnyType:$value);
  let assemblyFormat = "$rule `[` $ordinal `]` attr-dict `:` type($value)";
  let hasVerifier = 1;
}

def GFIR_ReadOp : GFIR_Op<"read", [
    DeclareOpInterfaceMethods<MemoryEffectsOpInterface>]> {
  let summary = "Read committed state or the current transaction candidate";
  let description = [{
    Reads through the state handle. In a module graph the committed value is
    read; inside a rule or method body the transaction candidate is read.
    The optional field path drills into struct fields before the dynamic
    table indices are applied.
  }];
  let arguments = (ins ACIR_StateType:$state,
      Variadic<ACIR_BitsType>:$indices, OptionalAttr<StrArrayAttr>:$fields);
  let results = (outs AnyType:$value);
  let hasCustomAssemblyFormat = 1;
  let hasVerifier = 1;
}

def GFIR_WriteOp : GFIR_Op<"write", [
    DeclareOpInterfaceMethods<MemoryEffectsOpInterface>]> {
  let summary = "Update a transaction candidate, nested field or indexed row";
  let arguments = (ins ACIR_StateType:$state, AnyType:$value,
      Variadic<ACIR_BitsType>:$indices, OptionalAttr<StrArrayAttr>:$fields);
  let hasCustomAssemblyFormat = 1;
  let hasVerifier = 1;
}

def GFIR_StructSetOp : GFIR_Op<"struct.set", [Pure]> {
  let summary = "Functionally update one struct field path of a value";
  let arguments = (ins AnyType:$record, AnyType:$value, StrArrayAttr:$fields);
  let results = (outs AnyType:$result);
  let hasCustomAssemblyFormat = 1;
  let hasVerifier = 1;
}

def GFIR_TableSetOp : GFIR_Op<"table.set", [Pure]> {
  let summary = "Functionally update one table element of a value";
  let arguments = (ins ACIR_TableType:$table, AnyType:$value,
      Variadic<ACIR_BitsType>:$indices);
  let results = (outs ACIR_TableType:$result);
  let hasCustomAssemblyFormat = 1;
  let hasVerifier = 1;
}

def GFIR_SwitchOp : GFIR_Op<"switch", [SingleBlock,
    RecursiveMemoryEffects]> {
  let summary = "Dispatch on literal integer keys with a default region";
  let description = [{
    Integer-key multiway dispatch for `match`. case_counts sizes one key
    group per case region; keys holds the flattened literal keys. Between
    different cases keys may repeat: the first matching case wins, matching
    Python `match` semantics.
  }];
  let arguments = (ins ACIR_BitsType:$subject,
      DenseI32ArrayAttr:$case_counts, DenseI64ArrayAttr:$keys);
  let results = (outs Variadic<AnyType>:$results);
  let regions = (region SizedRegion<1>:$defaultRegion,
      VariadicRegion<SizedRegion<1>>:$caseRegions);
  let hasCustomAssemblyFormat = 1;
  let hasVerifier = 1;
  let hasRegionVerifier = 1;
}

def GFIR_LoopOp : GFIR_Op<"loop", [SingleBlock,
    RecursiveMemoryEffects]> {
  let summary = "Execute a fixed range with ordered carried values";
  let arguments = (ins I64Attr:$trip_count, Variadic<AnyType>:$initial);
  let results = (outs Variadic<AnyType>:$results);
  let regions = (region AnyRegion:$body);
  let hasCustomAssemblyFormat = 1;
  let hasVerifier = 1;
  let hasRegionVerifier = 1;
}

def GFIR_StepOp : GFIR_Op<"step", [Terminator, MemoryEffects<[]>,
    AttrSizedOperandSegments]> {
  let summary = "Carry values to the next fixed-range iteration";
  let arguments = (ins Variadic<AnyType>:$values, Optional<ACIR_BitsType>:$break_if);
  // Custom assembly: the declarative form's `(` type($values) `)` cannot parse
  // the empty type list of a loop without carried values (`gfir.step() : ()`).
  let hasCustomAssemblyFormat = 1;
  let hasVerifier = 1;
}

def GFIR_OrdinalBitsOp : GFIR_Op<"ordinal_bits", [MemoryEffects<[]>]> {
  let summary = "Convert a bounded loop ordinal to unsigned Bits";
  let arguments = (ins I64:$ordinal);
  let results = (outs ACIR_BitsType:$value);
  let assemblyFormat =
      "$ordinal attr-dict `:` type($ordinal) `->` type($value)";
  let hasVerifier = 1;
}

def GFIR_GuardOp : GFIR_Op<"guard", [
    DeclareOpInterfaceMethods<MemoryEffectsOpInterface>]> {
  let summary = "Stop the enclosing rule here when the predicate is false";
  let description = [{
    A guard is a statement: when the predicate is false the enclosing rule
    stops immediately, its candidate writes are dropped, and the effects
    already executed before the guard keep the prefix semantics. The body
    vocabulary keeps the guard in program order, so this operation carries no
    check-recording side effect of its own.
  }];
  let arguments = (ins ACIR_BitsType:$predicate);
  let assemblyFormat = "$predicate attr-dict `:` type($predicate)";
  let hasVerifier = 1;
}

def GFIR_EffectOp : GFIR_Op<"effect", [
    DeclareOpInterfaceMethods<MemoryEffectsOpInterface>]> {
  let summary = "Capture an ordered assertion, log or report";
  let description = [{
    Assertions and observations in program order. The linker assigns
    check_id for assert and observation_id for log or report. Older packages
    can carry a separate diagnostic location.
  }];
  let arguments = (ins Variadic<AnyType>:$values, StrAttr:$kind,
      OptionalAttr<StrAttr>:$message, OptionalAttr<DictionaryAttr>:$spec,
      OptionalAttr<DictionaryAttr>:$check_id,
      OptionalAttr<DictionaryAttr>:$observation_id,
      OptionalAttr<DictionaryAttr>:$location);
  let hasCustomAssemblyFormat = 1;
  let hasVerifier = 1;
}

def GFIR_YieldOp : GFIR_Op<"yield", [Terminator, MemoryEffects<[]>]> {
  let summary = "Return the outputs of a graph or ordered body";
  let arguments = (ins Variadic<AnyType>:$values);
  let assemblyFormat = "attr-dict ($values^ `:` type($values))?";
  let hasVerifier = 1;
}

def GFIR_RuleOp : GFIR_Op<"rule", [IsolatedFromAbove,
    SingleBlock, RecursiveMemoryEffects]> {
  let summary = "Register an ordered autonomous transaction";
  let description = [{
    One rule of the owning module. The operands are the captured values and
    function_type maps captures to results; the body block arguments bind the
    captures in order. Guards appear as explicit statements at the head of the
    body, never as a separate region.
  }];
  let arguments = (ins SymbolNameAttr:$sym_name,
      TypeAttrOf<FunctionType>:$function_type, Variadic<AnyType>:$captures);
  let regions = (region AnyRegion:$body);
  let hasCustomAssemblyFormat = 1;
  let hasVerifier = 1;
  let hasRegionVerifier = 1;
}

def GFIR_MethodOp : GFIR_Op<"method", [IsolatedFromAbove,
    SingleBlock, RecursiveMemoryEffects]> {
  let summary = "Define an ordered interface running in its caller transaction";
  let description = [{
    One method of the owning module. function_type maps the explicit
    arguments to the results; the captures follow the explicit arguments as
    block arguments in the same order as the operands. The body executes in
    the caller's transaction and may read or write the module's own state,
    queues and memories.
  }];
  let arguments = (ins SymbolNameAttr:$sym_name,
      TypeAttrOf<FunctionType>:$function_type, Variadic<AnyType>:$captures);
  let regions = (region AnyRegion:$body);
  let hasCustomAssemblyFormat = 1;
  let hasVerifier = 1;
  let hasRegionVerifier = 1;
}

def GFIR_RootOp : GFIR_Op<"root"> {
  let summary = "Select the closed structured package entry definition";
  let arguments = (ins FlatSymbolRefAttr:$callee, StrAttr:$kind,
      OptionalAttr<DictionaryAttr>:$execution_policy,
      OptionalAttr<DictionaryAttr>:$system_samples);
  let hasCustomAssemblyFormat = 1;
  let hasVerifier = 1;
}

#endif // ACIR_DIALECT_GFIR_GFIROPS_TD
