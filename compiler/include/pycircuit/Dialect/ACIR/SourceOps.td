#ifndef PYCIRCUIT_DIALECT_ACIR_SOURCEOPS_TD
#define PYCIRCUIT_DIALECT_ACIR_SOURCEOPS_TD

def ACIR_SourceOnlyOpTrait : NativeOpTrait<"acir::ac::SourceOnlyOpTrait">;

class ACIR_SourceOp<string mnemonic, list<Trait> traits = []>
    : ACIR_Op<!strconcat("source.", mnemonic),
              !listconcat([ACIR_SourceOnlyOpTrait], traits)>;

// One Source ACIR unit is the direct translation of one Python source file. Nothing
// is inlined, flattened or expanded: every source construct keeps its own
// operation. Local verifiers prove types, region shapes, names and placement
// only; cross-unit visibility, acyclic call graphs and interface freshness
// belong to the unit and link stages, not to these verifiers. Handles are
// plain SSA values of the existing !ac.* reference types. Operation for
// operation this vocabulary mirrors the GFIR package; the link
// swaps each op one-to-one and never rewrites bodies.

// The graph region owns construction order. Bindings capture typed hardware
// templates in the enclosing graph (including forward references). Integer
// locals are carried by name; hardware data cannot drive these regions.
def ACIR_SourceStaticForOp : ACIR_SourceOp<"static_for",
    [SingleBlock, NoTerminator, RegionKindInterface, HasOnlyGraphRegion]> {
  // The outer loop is closed by literal initializers in iter_args. A nested
  // loop explicitly receives and returns each carried construction integer.
  let arguments = (ins Variadic<I64>:$initial, StrAttr:$index,
                       I64Attr:$count, ArrayAttr:$iter_args);
  let results = (outs Variadic<I64>:$results);
  let regions = (region AnyRegion:$body);
}
def ACIR_SourceStaticIfOp : ACIR_SourceOp<"static_if",
    [SingleBlock, NoTerminator, RegionKindInterface, HasOnlyGraphRegion]> {
  let arguments = (ins Variadic<I64>:$inputs, StrArrayAttr:$names,
                       ArrayAttr:$condition);
  let results = (outs Variadic<I64>:$results);
  let regions = (region AnyRegion:$thenBody, AnyRegion:$elseBody);
}
def ACIR_SourceStaticBindOp : ACIR_SourceOp<"static_bind"> {
  let arguments = (ins Variadic<AnyType>:$templates, DenseI32ArrayAttr:$active,
                       ArrayAttr:$targets, ArrayAttr:$expression,
                       StrArrayAttr:$names);
  let results = (outs Optional<I64>:$integer);
}
def ACIR_SourceStaticYieldOp : ACIR_SourceOp<"static_yield"> {
  let arguments = (ins Variadic<I64>:$values, StrArrayAttr:$names);
}
// An indexed wire endpoint, integer literal or fixed-width extract.
// Selector tables are in dense consumer order. Each selected producer is
// addressed by its own dense lane, independent of scheduling direction.
def ACIR_StaticGetOp : ACIR_Op<"static.get", [Pure]> {
  let arguments = (ins Variadic<AnyType>:$drivers, StrAttr:$kind,
                       DenseI32ArrayAttr:$sources, DenseI32ArrayAttr:$indices,
                       ArrayAttr:$values);
  let results = (outs AnyType:$result);
  let hasVerifier = 1;
}

def ACIR_SourceModuleOp : ACIR_SourceOp<"module", [
    Symbol, SingleBlock,
    RegionKindInterface, HasOnlyGraphRegion]> {
  let summary = "Define one module or system of this source unit";
  let description = [{
    One module definition of the unit. Instance parameters are the
    module_ref-typed inputs; clocked behavior is expressed by ac.source.rule and
    ac.source.method bodies and by ac.source.state declarations, never by physical clock
    or reset ports. root_kind selects whether this definition is a leaf
    module or the system the unit exposes; the linker promotes the chosen
    root into a gfir.root.
  }];
  let arguments = (ins StrAttr:$sym_name,
      TypeAttrOf<FunctionType>:$function_type,
      StrArrayAttr:$input_names, StrArrayAttr:$output_names,
      OptionalAttr<DictionaryAttr>:$argument_kinds,
      OptionalAttr<DictionaryAttr>:$result_kinds,
      OptionalAttr<StrArrayAttr>:$domains,
      OptionalAttr<ArrayAttr>:$parameters,
      OptionalAttr<StrAttr>:$root_kind,
      OptionalAttr<DictionaryAttr>:$execution_model,
      OptionalAttr<DictionaryAttr>:$system_samples,
      OptionalAttr<DictionaryAttr>:$source_owner);
  let regions = (region AnyRegion:$body);
  let hasCustomAssemblyFormat = 1;
  let hasVerifier = 1;
  let hasRegionVerifier = 1;
}

def ACIR_SourceModuleImportOp : ACIR_SourceOp<"module.import", [Symbol]> {
  let summary = "Declare a module exported by another source unit";
  let description = [{
    The interface half of an imported module: its signature, whether it is
    pure or clocked, and the method table callers may invoke. A root-only
    System also retains its role. Bodies, state and resources belong to the
    providing unit.
  }];
  let arguments = (ins StrAttr:$sym_name,
      TypeAttrOf<FunctionType>:$function_type,
      StrArrayAttr:$input_names, StrArrayAttr:$output_names,
      OptionalAttr<DictionaryAttr>:$argument_kinds,
      OptionalAttr<DictionaryAttr>:$result_kinds,
      StrAttr:$kind, ArrayAttr:$methods, OptionalAttr<ArrayAttr>:$parameters,
      OptionalAttr<StrAttr>:$root_kind);
  let hasCustomAssemblyFormat = 1;
  let hasVerifier = 1;
}

def ACIR_SourceStateOp : ACIR_SourceOp<"state", [
    DeclareOpInterfaceMethods<MemoryEffectsOpInterface>]> {
  let summary = "Declare a state variable and yield its handle";
  let description = [{
    One state cell declared by the module. The handle result carries the
    resource identity (!ac.state<T>) without payload bits. source_kind
    records whether the source declared it as a nominal value or a table.
  }];
  let arguments = (ins SymbolNameAttr:$sym_name, ACIR_HardwareType:$initial,
      OptionalAttr<StrAttr>:$source_kind);
  let results = (outs ACIR_StateType:$handle);
  let hasCustomAssemblyFormat = 1;
  let hasVerifier = 1;
}

def ACIR_SourceQueueOp : ACIR_SourceOp<"queue", [
    DeclareOpInterfaceMethods<MemoryEffectsOpInterface>,
    AttrSizedOperandSegments]> {
  let summary = "Declare a FIFO and yield its handle";
  let description = [{
    One FIFO declared by the module. in(...) binds the input side to module
    inputs (in_valid, in_data); out(...) binds the output-side ready to a
    module input, mirroring the source's ac.queue[...](in_valid=, in_data=,
    out_ready=) form. Unbound sides are driven by push / pop inside
    transactions.
  }];
  let arguments = (ins SymbolNameAttr:$sym_name, TypeAttr:$element,
      AnyAttrOf<[I64Attr, UI64Attr]>:$depth,
      AnyAttrOf<[I64Attr, UI64Attr]>:$latency, StrAttr:$policy,
      Optional<ACIR_BitsType>:$in_valid, Optional<AnyType>:$in_data,
      Optional<ACIR_BitsType>:$out_ready);
  let results = (outs ACIR_QueueType:$handle);
  let hasCustomAssemblyFormat = 1;
  let hasVerifier = 1;
}

def ACIR_SourceMemoryOp : ACIR_SourceOp<"memory", [
    DeclareOpInterfaceMethods<MemoryEffectsOpInterface>]> {
  let summary = "Declare a storage memory and yield its handle";
  let arguments = (ins SymbolNameAttr:$sym_name, TypeAttr:$element,
      StrAttr:$kind, I64Attr:$depth, OptionalAttr<StrAttr>:$access);
  let results = (outs ACIR_PrimitiveType:$handle);
  let hasCustomAssemblyFormat = 1;
  let hasVerifier = 1;
}

def ACIR_SourceInstanceOp : ACIR_SourceOp<"instance"> {
  let summary = "Declare a child module instance and yield its handle";
  let description = [{
    One child instance written in the source, named after the source binding
    or synthesized from the callee. The operands supply the callee's declared
    module_ref-typed instance parameters in declaration order; the handle
    result is the callee-typed module reference used by ac.source.call. The optional
    integer_actuals attribute binds the callee's static Integer parameters in
    declaration order, with expressions in the caller's scope.
  }];
  let arguments = (ins SymbolNameAttr:$sym_name, FlatSymbolRefAttr:$callee,
      OptionalAttr<DictionaryAttr>:$domains,
      OptionalAttr<ArrayAttr>:$integer_actuals, Variadic<AnyType>:$params);
  let results = (outs ACIR_ModuleRefType:$handle);
  let hasCustomAssemblyFormat = 1;
  let hasVerifier = 1;
}

def ACIR_SourceRegisterOp : ACIR_SourceOp<"register"> {
  let summary = "Retain the explicit pins and sampled Q of a DFF or DFFE";
  let arguments = (ins StrAttr:$instance_name, FlatSymbolRefAttr:$callee,
      ArrayAttr:$type_arguments, DictionaryAttr:$occurrence,
      Variadic<AnyType>:$inputs);
  let results = (outs AnyType:$q);
  let hasVerifier = 1;
}

def ACIR_SourceExplicitMemoryOp : ACIR_SourceOp<"memory.explicit"> {
  let summary = "Retain a native Memory with authored clock and reset pins";
  let arguments = (ins StrAttr:$instance_name, FlatSymbolRefAttr:$callee,
      ArrayAttr:$parameters, ArrayAttr:$type_arguments,
      DictionaryAttr:$occurrence, Variadic<AnyType>:$inputs);
  let results = (outs Variadic<AnyType>:$outputs);
  let hasVerifier = 1;
}

def ACIR_SourceCallOp : ACIR_SourceOp<"call", [
    DeclareOpInterfaceMethods<MemoryEffectsOpInterface>, AttrSizedOperandSegments]> {
  let summary = "Invoke a method, evaluate a child module or access a resource";
  let description = [{
    One operation for the source's call shapes: a self method call
    (`self["m"](...)`), a method call on a captured instance handle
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

def ACIR_SourceResultOp : ACIR_SourceOp<"result"> {
  let summary = "Refer to a result of this module's Rule for this cycle";
  let description = [{
    The source reads a rule name as the rule's value for this cycle; this
    operation is that read.
  }];
  let arguments = (ins FlatSymbolRefAttr:$rule, I64Attr:$ordinal);
  let results = (outs AnyType:$value);
  let assemblyFormat = "$rule `[` $ordinal `]` attr-dict `:` type($value)";
  let hasVerifier = 1;
}

def ACIR_SourceLoadOp : ACIR_SourceOp<"load", [
    DeclareOpInterfaceMethods<MemoryEffectsOpInterface>]> {
  let summary = "Read committed state or the current transaction candidate";
  let description = [{
    Reads through the state handle. At module scope the committed value is
    read; inside a rule or method body the transaction candidate is read.
    The field path drills into struct fields before the dynamic table
    indices are applied, mirroring `s[key]` and `t[i]` reads.
  }];
  let arguments = (ins ACIR_StateType:$state,
      Variadic<ACIR_BitsType>:$indices, OptionalAttr<StrArrayAttr>:$fields);
  let results = (outs AnyType:$value);
  let hasCustomAssemblyFormat = 1;
  let hasVerifier = 1;
}

def ACIR_SourceStoreOp : ACIR_SourceOp<"store", [
    DeclareOpInterfaceMethods<MemoryEffectsOpInterface>]> {
  let summary = "Write a transaction candidate, nested field or indexed row";
  let arguments = (ins ACIR_StateType:$state, AnyType:$value,
      Variadic<ACIR_BitsType>:$indices, OptionalAttr<StrArrayAttr>:$fields,
      OptionalAttr<StrArrayAttr>:$row_fields);
  let hasCustomAssemblyFormat = 1;
  let hasVerifier = 1;
}

def ACIR_SourceStructSetOp : ACIR_SourceOp<"struct.set", [Pure]> {
  let summary = "Functionally update one struct field path of a value";
  let arguments = (ins AnyType:$record, AnyType:$value, StrArrayAttr:$fields);
  let results = (outs AnyType:$result);
  let hasCustomAssemblyFormat = 1;
  let hasVerifier = 1;
}

def ACIR_SourceTableSetOp : ACIR_SourceOp<"table.set", [Pure]> {
  let summary = "Functionally update a table element or one field of it";
  let description = [{
    A row field path selects only that field or subtree of a rank-one table
    element. Other fields keep their value in every row, even for unknown
    indices. Without a field path the replacement is the entire element.
  }];
  let arguments = (ins ACIR_TableType:$table, AnyType:$value,
      Variadic<ACIR_BitsType>:$indices, OptionalAttr<StrArrayAttr>:$row_fields);
  let results = (outs ACIR_TableType:$result);
  let hasCustomAssemblyFormat = 1;
  let hasVerifier = 1;
}

def ACIR_SourceIfOp : ACIR_SourceOp<"if", [SingleBlock, RecursiveMemoryEffects]> {
  let summary = "Select values and statements on a condition";
  let description = [{
    The source's if / elif / else. Both arms execute in program order on the
    two-state path; assigned locals become the arm results.
  }];
  let arguments = (ins ACIR_BitsType:$predicate);
  let results = (outs Variadic<AnyType>:$results);
  let regions = (region AnyRegion:$thenBody, AnyRegion:$elseBody);
  let hasCustomAssemblyFormat = 1;
  let hasVerifier = 1;
  let hasRegionVerifier = 1;
}

def ACIR_SourceMatchOp : ACIR_SourceOp<"match", [SingleBlock, RecursiveMemoryEffects]> {
  let summary = "Dispatch on literal integer keys with a default region";
  let description = [{
    The source's `match`. case_counts sizes one key group per case region;
    keys holds the flattened literal keys. Between different cases keys may
    repeat: the first matching case wins, matching Python `match` semantics.
    Guards and capture patterns do not exist in the v1 source grammar.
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

def ACIR_SourceLoopOp : ACIR_SourceOp<"loop", [SingleBlock, RecursiveMemoryEffects]> {
  let summary = "Execute a fixed range with ordered carried values";
  let description = [{
    The source's `for i in range(n)` with its loop-carried locals. break
    lowers to the step's break_if and continue to a guarded remainder.
  }];
  let arguments = (ins I64Attr:$trip_count, Variadic<AnyType>:$initial);
  let results = (outs Variadic<AnyType>:$results);
  let regions = (region AnyRegion:$body);
  let hasCustomAssemblyFormat = 1;
  let hasVerifier = 1;
  let hasRegionVerifier = 1;
}

def ACIR_SourceStepOp : ACIR_SourceOp<"step", [Terminator, MemoryEffects<[]>,
    AttrSizedOperandSegments]> {
  let summary = "Carry values to the next fixed-range iteration";
  let arguments = (ins Variadic<AnyType>:$values,
      Optional<ACIR_BitsType>:$break_if);
  // Custom assembly: the declarative form's `(` type($values) `)` cannot parse
  // the empty type list of a loop without carried values (`ac.source.step() : ()`).
  let hasCustomAssemblyFormat = 1;
  let hasVerifier = 1;
}

def ACIR_SourceOrdinalOp : ACIR_SourceOp<"ordinal", [MemoryEffects<[]>]> {
  let summary = "Convert a bounded loop ordinal to unsigned Bits";
  let arguments = (ins I64:$ordinal);
  let results = (outs ACIR_BitsType:$value);
  let assemblyFormat =
      "$ordinal attr-dict `:` type($ordinal) `->` type($value)";
  let hasVerifier = 1;
}

def ACIR_SourceGuardOp : ACIR_SourceOp<"guard", [
    DeclareOpInterfaceMethods<MemoryEffectsOpInterface>]> {
  let summary = "Stop the enclosing rule here when the predicate is false";
  let description = [{
    A guard is a statement: when the predicate is false the enclosing rule
    stops immediately, its candidate writes are dropped, and the effects
    already executed before the guard keep the prefix semantics.
  }];
  let arguments = (ins ACIR_BitsType:$predicate);
  let assemblyFormat = "$predicate attr-dict `:` type($predicate)";
  let hasVerifier = 1;
}

def ACIR_SourceEffectOp : ACIR_SourceOp<"effect", [
    DeclareOpInterfaceMethods<MemoryEffectsOpInterface>]> {
  let summary = "Capture an ordered assertion, log or report";
  let description = [{
    The source's assert, log and report. The linker derives check and
    observation identities from the site dictionary. Older units can carry a
    separate diagnostic location.
  }];
  let arguments = (ins Variadic<AnyType>:$values, StrAttr:$kind,
      OptionalAttr<StrAttr>:$message, OptionalAttr<DictionaryAttr>:$spec,
      OptionalAttr<DictionaryAttr>:$site,
      OptionalAttr<DictionaryAttr>:$location);
  let hasCustomAssemblyFormat = 1;
  let hasVerifier = 1;
}

def ACIR_SourceYieldOp : ACIR_SourceOp<"yield", [Terminator, MemoryEffects<[]>]> {
  let summary = "Return the outputs of a graph or ordered body";
  let arguments = (ins Variadic<AnyType>:$values);
  let assemblyFormat = "attr-dict ($values^ `:` type($values))?";
  let hasVerifier = 1;
}

def ACIR_SourceRuleOp : ACIR_SourceOp<"rule", [IsolatedFromAbove,
    SingleBlock, RecursiveMemoryEffects]> {
  let summary = "Register an autonomous transaction of the module";
  let description = [{
    One @ac.rule of the module, instantiated in place from its template when
    the source registered one; the optional open `template` attribute
    ({callee, site}) records that origin. Rules take captures only - there
    are no explicit arguments. The optional guard region holds the source's
    guard=lambda; the linker inlines it as the first statement of the body.
  }];
  let arguments = (ins SymbolNameAttr:$sym_name,
      TypeAttrOf<FunctionType>:$function_type, Variadic<AnyType>:$captures);
  let regions = (region AnyRegion:$body,
      VariadicRegion<SizedRegion<1>>:$guard);
  let hasCustomAssemblyFormat = 1;
  let hasVerifier = 1;
  let hasRegionVerifier = 1;
}

def ACIR_SourceMethodOp : ACIR_SourceOp<"method", [IsolatedFromAbove,
    SingleBlock, RecursiveMemoryEffects]> {
  let summary = "Define an ordered interface running in its caller transaction";
  let description = [{
    One @ac.method of the module. function_type maps the explicit arguments
    to the results; the captures follow the explicit arguments as block
    arguments in the same order as the operands. The optional guard region
    holds the source's guard=lambda and is evaluated at the call site.
  }];
  let arguments = (ins SymbolNameAttr:$sym_name,
      TypeAttrOf<FunctionType>:$function_type, Variadic<AnyType>:$captures);
  let regions = (region AnyRegion:$body,
      VariadicRegion<SizedRegion<1>>:$guard);
  let hasCustomAssemblyFormat = 1;
  let hasVerifier = 1;
  let hasRegionVerifier = 1;
}

#endif // PYCIRCUIT_DIALECT_ACIR_SOURCEOPS_TD
