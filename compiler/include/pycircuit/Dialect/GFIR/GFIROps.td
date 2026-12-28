#ifndef ACIR_DIALECT_GFIR_GFIROPS_TD
#define ACIR_DIALECT_GFIR_GFIROPS_TD

include "pycircuit/Dialect/GFIR/GFIRDialect.td"
include "pycircuit/Dialect/ACIR/ACIRTypes.td"
include "mlir/IR/OpBase.td"
include "mlir/IR/RegionKindInterface.td"
include "mlir/IR/SymbolInterfaces.td"
include "mlir/Interfaces/SideEffectInterfaces.td"

class GFIR_Op<string mnemonic, list<Trait> traits = []>
    : Op<GFIR_Dialect, mnemonic, traits>;

def GFIR_ModuleOp : GFIR_Op<"module", [
    Symbol, SymbolTable, IsolatedFromAbove, SingleBlock,
    RegionKindInterface, HasOnlyGraphRegion]> {
  let summary = "Define a reusable structured module graph";
  let description = [{
    The function_type owns the ordered input and output types. Body arguments
    bind inputs and the final gfir.yield connects outputs. Static instances
    retain identity independently of their calls. Graph order is not an
    execution schedule; closed-package verification proves executable types,
    call bindings, value-operation admission and acyclic dependencies.

    A module of a package with gfir.hierarchy may also take module references.
    Each ref_formals row names one reference formal and the definition it
    accepts. References are bound per instance by gfir.instance ref_actuals;
    they carry identity only and never appear in the function type.
  }];
  let arguments = (ins StrAttr:$sym_name,
      TypeAttrOf<FunctionType>:$function_type, DictionaryAttr:$source_owner,
      StrArrayAttr:$input_names, StrArrayAttr:$output_names,
      OptionalAttr<ArrayAttr>:$ref_formals);
  let regions = (region AnyRegion:$body);
  let hasCustomAssemblyFormat = 1;
  let hasVerifier = 1;
  let hasRegionVerifier = 1;
}

// The graph region owns construction order. Bindings capture typed hardware
// templates in the enclosing graph (including forward references). Integer
// locals are carried by name; hardware data cannot drive these regions.
def GFIR_StaticForOp : GFIR_Op<"static_for",
    [SingleBlock, NoTerminator, RegionKindInterface, HasOnlyGraphRegion]> {
  // The outer loop is closed by literal initializers in iter_args. A nested
  // loop explicitly receives and returns each carried construction integer.
  let arguments = (ins Variadic<I64>:$initial, StrAttr:$index,
                       I64Attr:$count, ArrayAttr:$iter_args);
  let results = (outs Variadic<I64>:$results);
  let regions = (region AnyRegion:$body);
}
def GFIR_StaticIfOp : GFIR_Op<"static_if",
    [SingleBlock, NoTerminator, RegionKindInterface, HasOnlyGraphRegion]> {
  let arguments = (ins Variadic<I64>:$inputs, StrArrayAttr:$names,
                       ArrayAttr:$condition);
  let results = (outs Variadic<I64>:$results);
  let regions = (region AnyRegion:$thenBody, AnyRegion:$elseBody);
}
def GFIR_StaticBindOp : GFIR_Op<"static_bind"> {
  let description = [{
    A zero-output module has no SSA data result. The optional instance
    symbol then identifies its graph call at this construction site.
  }];
  let arguments = (ins Variadic<AnyType>:$templates, DenseI32ArrayAttr:$active,
                       ArrayAttr:$targets, ArrayAttr:$expression,
                       StrArrayAttr:$names, OptionalAttr<FlatSymbolRefAttr>:$instance);
  let results = (outs Optional<I64>:$integer);
}
def GFIR_StaticYieldOp : GFIR_Op<"static_yield"> {
  let arguments = (ins Variadic<I64>:$values, StrArrayAttr:$names);
}

def GFIR_InstanceOp : GFIR_Op<"instance", [Symbol]> {
  let summary = "Declare a static child module instance";
  let description = [{
    ref_actuals binds each reference formal of the callee, in the callee's
    order, to a local instance of this module or to a reference formal of this
    module that is forwarded. A forwarded formal creates no instance.
    An indexed_instance row selects a dense lane of a local declaration
    for each active lane of the consumer, in construction order.
  }];
  let arguments = (ins SymbolNameAttr:$sym_name, FlatSymbolRefAttr:$callee,
      OptionalAttr<ArrayAttr>:$ref_actuals);
  let assemblyFormat = "$sym_name `of` $callee attr-dict";
  let hasVerifier = 1;
}

def GFIR_RegisterOp : GFIR_Op<"register"> {
  let summary = "Register driven by explicit graph clock and reset pins";
  let arguments = (ins StrAttr:$instance_name, FlatSymbolRefAttr:$callee,
      ArrayAttr:$type_arguments, DictionaryAttr:$occurrence,
      Variadic<AnyType>:$inputs);
  let results = (outs AnyType:$q);
  let hasVerifier = 1;
}

def GFIR_ExplicitMemoryOp : GFIR_Op<"memory.explicit"> {
  let summary = "Retain a native Memory with authored clock and reset pins";
  let arguments = (ins StrAttr:$instance_name, FlatSymbolRefAttr:$callee,
      ArrayAttr:$parameters, ArrayAttr:$type_arguments,
      DictionaryAttr:$occurrence, Variadic<AnyType>:$inputs);
  let results = (outs Variadic<AnyType>:$outputs);
  let hasVerifier = 1;
}

def GFIR_AsyncRegOp : GFIR_Op<"async_reg"> {
  let summary = "Sample a level from another explicit clock domain";
  let description = [{
    The source clock identifies the input level's domain. Only the target
    clock samples the level. Reset asserts asynchronously and releases in the
    target domain. The final hardware refinement supplies the synchronizer.
  }];
  let arguments = (ins StrAttr:$instance_name, DictionaryAttr:$occurrence,
      StrAttr:$source_domain, StrAttr:$target_domain, StrAttr:$target_edge,
      StrAttr:$reset_polarity, ACIR_BitsType:$source_clock,
      ACIR_BitsType:$target_clock, ACIR_BitsType:$reset, ACIR_BitsType:$input);
  let results = (outs ACIR_BitsType:$output);
  let hasVerifier = 1;
}

def GFIR_AsyncFifoOp : GFIR_Op<"async_fifo"> {
  let summary = "Transfer ordered values between explicit clock domains";
  let description = [{
    Passing the same reset value with the same polarity selects a shared
    reset. With distinct values, either reset flushes the FIFO. Each side
    releases in its own clock domain and waits for its peer. Requests are
    sampled in their respective domains, subject to local availability.
  }];
  let arguments = (ins StrAttr:$instance_name, DictionaryAttr:$occurrence,
      I64Attr:$depth, StrAttr:$write_domain, StrAttr:$read_domain,
      StrAttr:$write_edge, StrAttr:$read_edge,
      StrAttr:$write_reset_polarity, StrAttr:$read_reset_polarity,
      ACIR_BitsType:$write_clock, ACIR_BitsType:$read_clock,
      ACIR_BitsType:$write_reset, ACIR_BitsType:$read_reset,
      ACIR_HardwareType:$input, ACIR_BitsType:$push, ACIR_BitsType:$pop);
  let results = (outs ACIR_HardwareType:$head, ACIR_BitsType:$write_available,
      ACIR_BitsType:$read_available);
  let hasVerifier = 1;
}

def GFIR_ClockSourceOp : GFIR_Op<"clock_source"> {
  let summary = "Declare a named clock sourced from a registered bit";
  let description = [{
    This is an identity wire. The final HWIR planner authenticates the actual
    storage bit and its parent clock, preserving the derived event's identity.
  }];
  let arguments = (ins ACIR_BitsType:$input, StrAttr:$domain,
      StrAttr:$source_domain, DictionaryAttr:$occurrence);
  let results = (outs ACIR_BitsType:$result);
  let hasVerifier = 1;
}

def GFIR_CallOp : GFIR_Op<"call", [
    DeclareOpInterfaceMethods<MemoryEffectsOpInterface>]> {
  let summary = "Invoke a logical interface on an existing receiver";
  let description = [{
    Exactly one of three receivers selects the callee: a local instance path
    (receiver), the owning module (self) or a reference formal of the owning
    module (ref_receiver, printed as ref(@formal)). A reference call is an
    ordered Method call; the formal resolves to an actual instance through the
    ref_actuals of the enclosing instances.
  }];
  let arguments = (ins OptionalAttr<SymbolRefAttr>:$receiver,
      OptionalAttr<FlatSymbolRefAttr>:$ref_receiver,
      OptionalAttr<StrAttr>:$interface, Variadic<AnyType>:$inputs,
      OptionalAttr<ArrayAttr>:$bindings,
      OptionalAttr<TypeAttrOf<FunctionType>>:$binding_type);
  let results = (outs Variadic<AnyType>:$outputs);
  let hasCustomAssemblyFormat = 1;
  let hasVerifier = 1;
}

def GFIR_PrimitiveOp : GFIR_Op<"primitive", [Symbol]> {
  let summary = "Declare a versioned executable native module contract";
  let arguments = (ins SymbolNameAttr:$sym_name, StrAttr:$native_kind,
      I64Attr:$version);
  let assemblyFormat =
      "$sym_name `native` $native_kind `version` $version attr-dict";
  let hasVerifier = 1;
}

def GFIR_VarOp : GFIR_Op<"var", [Symbol,
    DeclareOpInterfaceMethods<MemoryEffectsOpInterface>]> {
  let summary = "Declare persistent state owned by this module instance";
  let description = [{
    Initialization and reset may use different closed values. When a
    reset value is absent, reset restores the initializer.
  }];
  let arguments = (ins SymbolNameAttr:$sym_name, AnyType:$initial,
      Optional<AnyType>:$reset_value);
  let assemblyFormat =
      "$sym_name `init` $initial (`reset` `(` $reset_value^ `:` type($reset_value) `)`)?"
      " attr-dict `:` type($initial)";
  let hasVerifier = 1;
}

def GFIR_ReadOp : GFIR_Op<"read", [
    DeclareOpInterfaceMethods<MemoryEffectsOpInterface>]> {
  let summary = "Read committed state or the current transaction candidate";
  let arguments = (ins FlatSymbolRefAttr:$state);
  let results = (outs AnyType:$value);
  let assemblyFormat = "$state attr-dict `:` type($value)";
  let hasVerifier = 1;
}

def GFIR_StructUpdateOp : GFIR_Op<"struct.update", [Pure]> {
  let summary = "Return a Struct value with one field path replaced";
  let description = [{
    A pure ordered-body expression in a hierarchy package. Unchanged
    leaves retain their exact input values. This is not a state write.
  }];
  let arguments = (ins ACIR_StructType:$record, AnyType:$value,
                       StrArrayAttr:$fields);
  let results = (outs ACIR_StructType:$result);
  let assemblyFormat =
      "$record $fields `,` $value attr-dict `:` functional-type(operands, results)";
  let hasVerifier = 1;
}

def GFIR_WriteOp : GFIR_Op<"write", [
    DeclareOpInterfaceMethods<MemoryEffectsOpInterface>]> {
  let summary = "Update a transaction candidate, nested field or indexed row";
  let arguments = (ins FlatSymbolRefAttr:$state, AnyType:$value,
      Optional<AnyType>:$index, OptionalAttr<StrArrayAttr>:$fields,
      OptionalAttr<StrArrayAttr>:$row_fields);
  let hasCustomAssemblyFormat = 1;
  let hasVerifier = 1;
}

def GFIR_RuleOp : GFIR_Op<"rule", [Symbol, IsolatedFromAbove,
    SingleBlock, RecursiveMemoryEffects]> {
  let summary = "Register an ordered autonomous transaction";
  let arguments = (ins SymbolNameAttr:$sym_name,
      TypeAttrOf<FunctionType>:$function_type, Variadic<AnyType>:$captures);
  let regions = (region AnyRegion:$body);
  let hasCustomAssemblyFormat = 1;
  let hasVerifier = 1;
  let hasRegionVerifier = 1;
}

def GFIR_ResultOp : GFIR_Op<"result"> {
  let summary = "Refer to a result of this module's autonomous Rule";
  let arguments = (ins FlatSymbolRefAttr:$rule, I64Attr:$ordinal);
  let results = (outs AnyType:$value);
  let assemblyFormat = "$rule `[` $ordinal `]` attr-dict `:` type($value)";
  let hasVerifier = 1;
}

def GFIR_MethodOp : GFIR_Op<"method", [Symbol, IsolatedFromAbove,
    SingleBlock, RecursiveMemoryEffects]> {
  let summary = "Define an ordered interface in its caller transaction";
  let description = [{
    In a hierarchy package a Method may capture graph values of its own
    Module. The function type describes only explicit arguments and results.
    Captures follow the explicit arguments in the body and bind at the
    actual receiver, independently of the caller's data arguments.
  }];
  let arguments = (ins SymbolNameAttr:$sym_name,
      TypeAttrOf<FunctionType>:$function_type, OptionalAttr<DictionaryAttr>:$writable,
      Variadic<AnyType>:$captures);
  let regions = (region AnyRegion:$body);
  let hasCustomAssemblyFormat = 1;
  let hasVerifier = 1;
  let hasRegionVerifier = 1;
  let extraClassDeclaration = [{
    auto getExplicitArguments() {
      return getBody().front().getArguments().take_front(getFunctionType().getNumInputs());
    }
    auto getCaptureArguments() {
      return getBody().front().getArguments().drop_front(getFunctionType().getNumInputs());
    }
  }];
}

def GFIR_IfOp : GFIR_Op<"if", [SingleBlock, RecursiveMemoryEffects]> {
  let summary = "Select ordered values and transaction candidates";
  let arguments = (ins AnyType:$predicate);
  let results = (outs Variadic<AnyType>:$results);
  let regions = (region AnyRegion:$thenBody, AnyRegion:$elseBody);
  let hasCustomAssemblyFormat = 1;
  let hasVerifier = 1;
  let hasRegionVerifier = 1;
}

def GFIR_LoopOp : GFIR_Op<"loop", [SingleBlock, RecursiveMemoryEffects]> {
  let summary = "Execute a fixed range with ordered carried values";
  let arguments = (ins I64Attr:$trip_count, Variadic<AnyType>:$initial);
  let results = (outs Variadic<AnyType>:$results);
  let regions = (region AnyRegion:$body);
  let hasCustomAssemblyFormat = 1;
  let hasVerifier = 1;
  let hasRegionVerifier = 1;
}

def GFIR_StepOp : GFIR_Op<"step", [Terminator, MemoryEffects<[]>, AttrSizedOperandSegments]> {
  let summary = "Carry values to the next fixed-range iteration";
  let arguments = (ins Variadic<AnyType>:$values, Optional<AnyType>:$break_if);
  let hasCustomAssemblyFormat = 1;
  let hasVerifier = 1;
}

def GFIR_OrdinalBitsOp : GFIR_Op<"ordinal_bits", [MemoryEffects<[]>]> {
  let summary = "Convert a bounded loop ordinal to unsigned Bits";
  let arguments = (ins I64:$ordinal);
  let results = (outs ACIR_BitsType:$value);
  let assemblyFormat = "$ordinal attr-dict `:` type($ordinal) `->` type($value)";
  let hasVerifier = 1;
}

def GFIR_GuardOp : GFIR_Op<"guard", [
    DeclareOpInterfaceMethods<MemoryEffectsOpInterface>]> {
  let summary = "Require a known true predicate at this point in the transaction";
  let arguments = (ins AnyType:$predicate);
  let assemblyFormat = "$predicate attr-dict `:` type($predicate)";
  let hasVerifier = 1;
}

def GFIR_EffectOp : GFIR_Op<"effect", [
    DeclareOpInterfaceMethods<MemoryEffectsOpInterface>]> {
  let summary = "Capture an ordered assertion or observation";
  let arguments = (ins Variadic<AnyType>:$values, StrAttr:$kind,
      OptionalAttr<StrAttr>:$message, OptionalAttr<DictionaryAttr>:$spec,
      OptionalAttr<StrArrayAttr>:$logical_owner,
      OptionalAttr<DenseI32ArrayAttr>:$source_site);
  let hasCustomAssemblyFormat = 1;
  let hasVerifier = 1;
}

def GFIR_YieldOp : GFIR_Op<"yield", [Terminator, MemoryEffects<[]>]> {
  let summary = "Return the outputs of a graph or ordered body";
  let arguments = (ins Variadic<AnyType>:$values);
  let assemblyFormat = "attr-dict ($values^ `:` type($values))?";
  let hasVerifier = 1;
}

def GFIR_RootOp : GFIR_Op<"root"> {
  let summary = "Select a closed GFIR entry definition";
  let arguments = (ins FlatSymbolRefAttr:$callee, StrAttr:$kind,
      OptionalAttr<DictionaryAttr>:$execution_policy,
      OptionalAttr<DictionaryAttr>:$system_samples,
      OptionalAttr<DictionaryAttr>:$functional_step);
  let hasCustomAssemblyFormat = 1;
  let hasVerifier = 1;
}

#endif // ACIR_DIALECT_GFIR_GFIROPS_TD
