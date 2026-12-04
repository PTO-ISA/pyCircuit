# Source-unit workflow

pyCircuit captures ordinary Python hardware descriptions, resolves and lowers
hardware semantics in MLIR, and emits C++ and Verilog from the same verified
final artifact. There is one public compile/link/emit route. Capture never
executes design functions.

The [functional numeric provider example](../reference/functional-float-source-units.md)
shows reusable independent source functions, response Structs and explicit
provider closures. Its public build driver emits C++ and Verilog from each
same linked design; the generated boundary carries values and numerical effects
while an external consumer retains scheduling and architectural state ownership.

## Selecting execution strategy

The [shared execution extension](shared-functional-timing-model.md) lets one
`@ac.module(execution={...})` source declare a deterministic worker plus finite
FIFO/II timing. `pycircuit link --execution functional|timing` authenticates the
same explicit unit closure, proves the bounded projection contract and derives
the selected entry in common IR. Both `cpp` and `verilog` can emit that final.
Original definitions remain available to normal System callers. This adds no
second source compiler, arithmetic DUT or backend-only semantics.

`pycircuit run EXAMPLE --execution STRATEGY --model QUALIFIED_MODEL --inputs
requests.json --target BACKEND` drives the generated typed entry through normal
Runtime/managed RTL checks and commit. Functional uses logical steps; timing
also takes `--cycles` and `--consumer-start`. The run receipt records execution,
not oracle approval. The example helper's explicit `PROVIDER_UNITS` and
`MODEL_SOURCES` close public providers and model units independently from their
consuming System bench. See the example README for portable commands.

## Ownership through the compiler

The public commands separate source publication, linking and emission. Each
stage checks its input before publishing outputs; neither backend recaptures
Python or infers a different hardware meaning.

The separately versioned [transactional resource IR](transactional-resource-ir.md)
currently supports structural verification through `pycircuit-opt` only. Its
`unlinked`/`linked` stages are not source units or executable hardware; the
existing publication, link, saved-anchor and emit boundaries reject them.

| Stage | Existing owner | Responsibility |
| --- | --- | --- |
| Capture | `_source_capture.py`, `_source_transport.py` | Read a stable source snapshot, parse Python syntax and serialize the existing private AST transport. Design functions are never executed. |
| Compile and publish | `_source_compile.py`, `SourceUnit.cpp` | Invoke native source lowering, verify the resulting body/interface pair and atomically publish the unit, interfaces and dependency metadata. |
| Resolve and lower | `AnalyzeRuleWrites`, `InferSourceBindings`, `LowerPythonSource` | Resolve actual providers and bindings; infer hardware types, storage ownership, effects and rule dependencies; lower to existing common operations. |
| Inspect typed calls | `SourceMethodSummariesAnalysis`, `AnalyzeSourceMethods` | Check the complete Method call closure and recursion, then prove conservative total admission for reachable guards and effect-branch selections. These IR-only facts live in ACIRAnalysis; the pass lives in ACIRTransforms. |
| Normalize reused entries with parameterized state | `SourceEntryBoundary`, `EntryBoundary` | Establish one stateless bound root instance and independently prove its public interface, actuals and provenance before transaction planning. Preserve ordinary retained-definition checks and logical top identity. |
| Inspect transaction state | `SourceTransactionStateAnalysis`, `AnalyzeTransactionStateSSA` | Build a read-only plan of whole-Bits candidate data/write-intent pairs, bounded branch joins, scalar and admitted nominal local joins, invocation snapshots, source-path availability and ordered guard/selection controls. Link uses this before lowering packages containing source transaction operations. |
| Route transactions | `ACIRToGFIR`, `ac-route-transactions` | Normalize source calls/candidates into typed hierarchy routes, logical state/update pairs and sampled/effect metadata. Authenticate against original source, then independently verify the GFIR routed anchor before atomic replacement. |
| Refine storage | `GFIRToHWIR`, `ac-lower-transactions` | Convert verified logical state to physical storage; independently check SSA/pin correspondence and strict HWIR final legality before atomic replacement. Hardware-only graphs retain their normal verification limits. |
| Simplify and describe | `SimplifyRecordWires`, `ExtractSourceInterface` | Simplify immutable record wiring and derive the public interface from verified hardware. Preserve nominal identity, dependencies and source ownership. |
| Verify published authority | `SourceHeaderRegistry`, `SourceBodySnapshots` | Check provider declarations, imports and body/interface agreement. An imported declaration does not acquire a caller's defaults or type authority. |
| Link | `_driver.py`, `SourceLink.cpp` | Consume the complete explicit unit closure, resolve imports to definitions, construct the selected root and verify the final hardware package. |
| Common analysis | `ACIRAnalysis`, including `HardwareAnalysis` and its dependency, source-check and Work-partition owners | Share packed widths, nominal field layouts, dependency/effect checks and scheduling facts between targets. GFIRValidation and HWIRValidation own the stage-specific package entrypoints. |
| Emit | `_emit.py`, `compiler/tools/emit.cpp`, existing target definition emitters | Consume the same verified final snapshot and realize C++ field planes or packed Verilog values. Retain source-owned output inventories and generated CMake metadata. |
| Execute | `pyc6_runtime`, `SystemRunner`, `SimSystem` | Work observes old state. Complete whole-system Precheck/Precommit before any root Xfer; failure discards proposals. |

The [compiler pipeline](../architecture/compiler-pipeline.md#ir-stages-and-library-boundaries)
maps source ACIR, routed GFIR and final HWIR to their library boundaries.
Public `anchor` and `final` targets select GFIR and HWIR respectively.

## Verify handwritten structured GFIR

For compiler development, a closed MLIR package with `gfir.contract = 1 : i64`
and one `gfir.root` can enter at the native GFIR boundary. Both generation paths
use the same structural analysis of module calls, field dependencies, state
ownership, and Rule admission. The behavioral path emits logical evaluation and
state proposals for the built-in gfsim runtime. The emitted support header adapts
the existing FIFO and RAM kernels and sampled clock evaluation. The generated
DUT uses ordinary `SimSystem::AddModule` registration and the same installed
Runtime as final C++. The hardware path verifies physical storage and controls in
HWIR before emitting final C++ or Verilog.

For a combinational root with scalar Bits results, an optional native entry evaluates
all results in one call. Generate it with `--input-stage gfir --target cpp --cpp-entry
known-pure`. The generated root exposes `pyc_known_inputs`, `pyc_known_outputs` and
the static function `pyc_try_evaluate_known(inputs, outputs)`. Fields use the same
legalized port names and declaration order as the root. Scalar carriers hold up to
64 bits and are interpreted at the declared GFIR width. A one-dimensional Bits
Table input borrows its owning gfsim wire for the duration of the call; the caller
must keep it alive and stable. The native function checks the selected rows and
publishes every result together on success. A false return preserves the caller's
output object. The ordinary `Work()` also uses native evaluation for eligible scalar getters,
including modules with a single result. If a required input or row contains X/Z,
it uses the four-state evaluator. The emitter
diagnoses roots whose result dataflow cannot use this entry.

In the module graph, `ac.table.view` with `kind = "rotate"` reorders the
rows of a one-dimensional Table of Bits. For length `N` and static offset
`k`, result row `i` contains source row `(i + k) mod N`, including its X/Z
bits. A Rule can combine the rotated value with a new sample and write the
result to a state variable to advance a delay line.

Behavioral emission also compacts a verified scalar delay line into this
representation when one Rule owns the full shift, all writes share the same
hold condition, and the delay states have the same initial value.
The rewrite preserves the original computations, sampled state ownership and
four-state selection. Use `pycircuit-opt --gfir-compact-history-state` to
materialize the same logical Table in a closed GFIR file before hardware
lowering.

```mermaid
flowchart LR
    G["Closed GFIR package"] --> V["Structured verification"]
    V --> N["Recover indexed Table writes when proven"]
    N --> D["Compact same-enable history when proven"]
    D --> B["Behavioral C++ with gfsim"]
    V -->|"Optional explicit history compaction"| D
    D -->|"With pycircuit-opt"| H
    V --> H["Verified HWIR"]
    H --> C["Final C++ with gfsim"]
    H --> R["Verilog"]
```

```sh
pycircuit-opt design.gfir.mlir --gfir-verify --mlir-print-debuginfo -o verified.gfir.mlir
pycircuit-emit verified.gfir.mlir --input-stage gfir --target cpp > behavior.json
pycircuit-opt verified.gfir.mlir --gfir-to-hwir --ac-verify-hardware -o final.mlir
pycircuit-emit final.mlir --target cpp > final-cpp.json
pycircuit-emit final.mlir --target verilog > rtl.json
```

For closed four-state replay, emit the same verified GFIR with
`--input-stage gfir --target cpp --cpp-entry observed-replay`. The generated
`pyc_dut::ObservedReplay` owns a single module root without source
observations and runs its ordinary samples in order. The driver supplies
`pyc_dut::Inputs` for each sample and a
`Projection<Result, Low, Width>` for each output or bit range it needs. Each
projection pairs increasing sample indices with writable record slots of the
same length. Keep inputs and indices immutable and use disjoint writable
record spans during the call. Use the generated port map for result ordinals
and field offsets. Read a result with an availability companion as a whole.

The runner fills a record only after the corresponding sample succeeds. Its
value comes from that sample's Work, and its epoch identifies the successful
commit. A failed sample leaves its record slots untouched and stops replay.
Unrequested outputs that directly expose committed aggregate state can skip
publication. Ordinary DUT and RTL output interfaces remain eager.

Use `pycircuit-opt --gfir-project-fields --gfir-verify` to materialize private
field projections in a closed GFIR package for both backends. The pass follows
static Struct fields and in-bounds constant Table rows through private calls.
It keeps the original public root signatures and preserves the producing
Rule's availability. Apply it explicitly when evaluating a projected package.
HWIR can omit a private aggregate result with no consumers in the linked graph.

Use `pyc_dut(workers)` or a generated System's `--workers` option to let a
behavioral model dispatch eligible sibling module preparations through the
built-in `gfsim::WorkExecutor`. The compiler follows the existing field
dependencies and groups sibling calls that use frozen arguments and disjoint
instance storage.
The model freezes required inputs from committed state and local-occupancy
FIFOs before dispatch. It joins all tasks before the existing checks and
commit sequence.
An output with availability that can be read before its instance prepares
keeps that instance in serial evaluation, preserving retry order after a
failed sample.
With one worker or insufficient work, preparation runs on the calling thread.

Behavioral C++ generation can recover an indexed `gfir.write` from a whole
Struct assignment when SSA and verified module bindings prove that the Table
field performs one indexed update on the same committed Table. The rewrite
preserves sibling field writes and four-state guard and index semantics.
Recovery reaches private state owners through clocked Module calls, including
definitions instantiated more than once. A pure producer whose signature is
extended must have a single static instance in the package. The emitter
verifies the rewritten package before emission. To inspect it or use
it as input to hardware lowering, run
`pycircuit-opt verified.gfir.mlir --gfir-recover-row-write -o recovered.gfir.mlir`.

Use the generated DUT interface and port metadata to apply the same samples to
each result. The GFIR package declares logical bindings and ordered effects.
Sampling, preparation, checks, and whole-system commit use the existing runtime
contract. The native entry covers the generated default rising domain and Module
wrappers with named scalar clock/reset input pairs. Each clocked child of an
explicit wrapper receives its mapped pair and owns its clock history. Such
wrappers use managed RTL, with the domain pins carried as ordinary public inputs
and the legacy implicit domain pair recorded as null.
The `structured-gfir-availability` compiler test exercises field-sensitive root
output availability and failure rollback with gfsim and managed RTL. Distinct
ports and individual Struct fields retain their own conditions through
construction and projection. An exported aggregate is available when all of
its fields are available. Pure and clocked Module calls can receive a scalar
input together with its compiler-owned availability. A child Module can
receive a Struct of Bits fields with a separate condition for each field.
HWIR carries those leaves on private inputs and reconstructs the declared
Struct in the child.

Scalar Bits arithmetic, comparisons, bitwise operations, concatenation,
slicing, and resizing require all operands to be available. A known carrier
value can still be unavailable. A selection derives availability from the
selector and the participating arms. A straight-line Rule checks availability
where a guard, whole-state write or return requires a value, including through
strict scalar computations and reads of the Rule's candidate.

An ordered FIFO `view` or `out` obtains the committed head. An empty queue
blocks the Rule at that statement. An ordered `in` requires committed capacity
under `local_occupancy`. With `downstream_pop`, a raw recipient or a local
Rule's admitted `out` can supply credit. An earlier `out` in the same Rule
can supply credit to a later `in`. For a selected `out` the own-credit
selector is a scalar Module input captured by the Rule. The complete Rule's
admission controls its results and all staged transfers. An ordered
`gfir.if` can select transactional Memory operations. Its zero-result arms
can also use FIFO `in`, `out`, and `view`, with one contributor per driven
direction. A direct Rule body can combine FIFO and RAM operations. A
selected resource arm on a System root can record observations.
Synchronous RAM results use the actual response port's live bit. The old head
or response can be available on a held or falling sample. Transfers and response
aging use successful rising edges.

```mermaid
flowchart LR
    S["Committed FIFO head or RAM response"] --> R["Ordered child Rule"]
    R --> C["Actual child output and availability"]
    C --> P["Parent projection or Module input"]
    P --> G["Reached guard, write, or return"]
    P --> O["Parent output and availability"]
```

A demand for an unavailable value blocks at that statement. Earlier reached
checks retain their order, and an available X or Z still follows the consumer's
four-state contract. The HWIR projection uses private, typed field results when
callers use a Struct port whose fields have different availability. The
behavioral path keeps the existing field evaluation schedule. An independent
committed-state field can feed a peer before the child prepares its gated
fields. Published anchors use the public source-unit workflow.

Fixed-range `gfir.loop` carries typed values and shares the enclosing Rule's
transaction candidate throughout one sample. Its ordinal block argument is
`i64`. The `gfir.ordinal_bits` operation converts that argument to a closed
Bits width validated against the trip count. Behavioral C++ emits a loop.
HWIR expands the same iterations into SSA within the shared expansion budget.
With `gfir.step (%next) : (!value) break_if %stop : !b1`, a known true stop
returns the current iteration's carried values and clears natural completion.
A reached unknown stop enters the sampled check sequence. A zero-trip loop
returns its initial values and natural completion without executing the body.

An ordered Rule can call a guard-free Method along an instance path such as
`@relay::@store["update"]`. The Rule gives each actual state declaration a
candidate slot. Repeated calls see earlier writes to that slot, including
when a receiver owns several Bits, Struct, or Table states. Each independent
Rule starts with the same committed values. A late guard cancels all of its
candidates. HWIR forwards admitted candidates along the same instance paths
through private ports.

A Method declares a writable formal with
`attributes {writable = {owner = 0 : i64}}` and addresses it as `@owner`.
An ordered call can use `bindings(0 = @relay::@store::@record["count"])`.
Both `self` and instance receivers use this binding form. The bound formal is
in the function type. The SSA operand list supplies the remaining formals.
Bindings can identify a complete owner, a Struct field, or a proven in-range
Table row. The caller evaluates the index at entry. A nested Method can
forward that view, and the bound formal's SSA value is an entry snapshot.

A Rule on the selected generated-default-domain root can use
`gfir.effect assert` in its direct body or a selected arm. The predicate is
captured at the statement. Each Work uses final Rule admission and the
interpreted reset mask to activate it.
Sampling and guard checks precede assertions. A failed assertion leaves state
and clock history at their previous committed values, including in generated
System runs.

Rules on a closed System root can use `gfir.effect log` and
`gfir.effect report` in the direct body or a selected arm. The effects
preserve their statement values and publish through gfsim after the
transaction admits and the whole sample succeeds. A direct observation can
demand a scalar with compiler-owned availability. It blocks the Rule at
that statement if the scalar is unavailable. Available X and Z remain
payload bits. A late false guard suppresses earlier effects in the same
Rule. Known admitted held, falling, and reset samples can publish.

An optional `ac.payload_constraint` on a state variable, native FIFO or Memory
declaration, or native resource instance uses the existing source hardware
constraint format. GFIR verifies the constraint against the actual closed
storage or element type, including its nominal identity and Boolean or Integer
domain where present. HWIR uses the verified physical layout.

## Final artifact interfaces

The C++ and Verilog representations differ, but element order, field identity,
four-state value/known/Z information and clock/commit behavior must agree. For
example, admitting a Table-valued Struct field requires a matching declaration,
shared packed-layout analysis, source construction and projection, and transport
through both emitters. A verifier change alone does not establish support.

Verilog emission preserves the native root module name in
`generated.json` as `root_rtl_name`. External tools may use this identity instead
of guessing it from source function names. This metadata does not rename the
root or change internal identifier encoding. Older receipts remain readable for
managed replacement.

The Verilog target emits SystemVerilog. The RTL bundle includes the shared
`pycircuit_types` package only when emitted RTL references one of its typedefs
or signed static arithmetic functions. Packed types retain their transitive
typedef dependencies. The arithmetic functions assign their results to the
function name.

Yosys 0.33 and 0.70 can read and elaborate the scalar and signed static
arithmetic CodeGen fixtures with `read_verilog -sv`. When `yosys` is available
on `PATH`, `rtl-package-yosys.test` checks the generated outputs with `sat -verify`.
When reading a split RTL bundle, read `design_top.sv` before its module files
so any shared package is available. The arithmetic helper calls carry no size
cast because the helpers already return `logic signed [63:0]`; a sized cast
whose base is a call prevents some consumers from elaborating the enclosing
parameterized width. Icarus Verilog 12.0 elaborates both fixtures under that
form, and `signed-static-arithmetic-rtl.test` runs it.

Both targets emit `ports.json` from the same verified root bindings and layout.
Schema version 1 records `target` and lists exported `inputs` and source `outputs` with logical name,
legalized `wire`, signature `ordinal`, resolved packed `width`, and packed leaf
`fields` (`path`, `low`, `width`). Outputs retain their `availability` companion
wire or null. `domains.clock/reset` identify input ordinals or null; the input
list includes compiler-generated physical domain ports. `controls` lists extra
public availability and, for managed Verilog only, lifecycle ports with direction,
role, wire and width. C++ does not advertise RTL lifecycle ports. Internal
defaulted/routed ports and `pyc_reset_active` are not external
ports. For a System, this describes the generated DUT wrapper, not the separate
zero-port simulation harness. The metadata does not itself select export policy
or assign external aliases.

Root integer parameters use `pycircuit link --parameters bindings.json`, where
the file is an array such as `[{"name":"W","value":"65"}]`. Values are canonical
signed decimal strings, not JSON numbers or expressions. Names must be unique
declared integer parameters. The compiler binds in declaration order; omitted
parameters retain provider defaults, including defaults referring to earlier
parameters. A required parameter without a binding fails. Duplicate JSON keys,
extra fields, unknown names and noncanonical decimals fail before publication.
The driver snapshots the input once and forwards only that snapshot to the
native linker; final IR records the selected actual bindings.

Method argument/result contracts are instantiated using the receiver's Module
bindings, including independently compiled providers and forwarded parameters.
The existing Method-closure analysis checks each distinct actual binding before
transaction routing can erase unused Methods. Provider defaults do not justify
constant-fit or width legality for a different instance. This includes retained
non-generic definitions emitted alongside the selected root.

`pycircuit link --reset-semantics strict|if_one` selects one root policy in the
final artifact. Default `strict` rejects X/Z reset on a rising sample. `if_one`
activates reset only for known 1; 0/X/Z enter normal operation. Both targets,
all primitive reset inputs and all reset-masked source checks use this policy.
Unknown clock, effective enable and reached guard/effect selectors still fault.
No source unit, per-instance setting or emission option overrides the final policy.
Generated receipts and simulation results record `reset_semantics`; legacy final
artifacts without the attribute have strict semantics.

For ordinary single-domain register hierarchies, `emit --target verilog
--rtl-mode physical` selects physical-edge execution. The default remains
managed execution. Physical mode keeps data and compiler domain ports public;
checks aggregate internally before any edge commits. It preserves declared
closed startup values and synchronous reset, and reports
`PYCIRCUIT_PHYSICAL_FAULT` on invalid controls or clock transitions. Simulation
then freezes state; a physical reset does not clear the fault. Runners must reject
that diagnostic even if a testbench later prints success. First-failure
`PYCIRCUIT_FAULT_DETAIL` JSON lines identify time, actual instance, check or
primitive control, reason and retained source locations; related control values
are evidence rather than unique causal attribution. Details preserve the same
failure and commit policy. This is not a host
Work/Discard interface. Residual non-guard checks, observations, non-register
resources, multiple domains, clock-data use and dynamic initializers require
managed execution. See [physical export](physical-rtl-export.md) for the precise
timing and verification policy.

Likewise, a pure region's admitted operations must be supported by both target
emitters. Nested Table construction and mapping inside an existing TableMap
use that operation's checked region and field-sensitive emission. TableMatch
retains its scalar predicate boundary until equivalent target support is
implemented and independently verified. Backend failures must not become a
fallback implementation or a second semantic path.

The [serial Rule/Method extension](../rfcs/serial-rule-method/README.md) has
a bounded source-to-typed-effects producer and shared native call/state analyses.
Source compilation retains explicit state reads/writes and Method calls.
Guarded nested Rules and standalone conditional observations enter this typed
route even without Method declarations or dummy state. The conditional-call/effect
and local nominal-join candidate is awaiting acceptance; this workflow describes
its scope without claiming fresh gate or execution results. Native sampled admission
verifies closed metadata, ordered path-sensitive admission prefixes, real D/E
and domain routes, private terminal uses, Collection limits,
and per-occurrence sampling plans. Source bodies/interfaces cannot supply the
routed/final-only attributes. The routing pass materializes these records for
all transactions, including literal true/false, state-free and read-only cases.
Original-source authentication checks captures, candidate versions, guard and
selection identities/locations, original branch paths, invocation bindings and
exact affected-definition inventories before standalone routed verification
checks the retained SSA, wiring and dependency closure. A separate refinement
proof checks logical-to-physical storage correspondence before strict final
verification. Each transition verifies a detached candidate before replacement;
mappings locate objects but do not supply semantic authority. The
[routed-anchor contract](../architecture/routed-anchor.md) defines these native
boundaries, stage markers, graph/executable distinction and retained snapshots.

After original-source authentication, routing folds known-one terms in the
admission prefix. A Queue push or pop with a literal-one root path can carry its
raw readiness or validity directly to the check and known-one comparison.
Standalone verification ties the compact form to the retained proposal path
and the actual Queue allocation. Guard checks use the original ordered reach
and resource demand in both targets.

C++ and managed RTL consume the same sampling plan, freeze physical pins and
ordered checks during Work/PREPARE, and commit pending history only after
whole-system success. False-fire, held and falling samples maintain legal
history; Discard and failure preserve committed history. Focused final-IR
execution has native workers 1/2 and four-state RTL evidence. The public dynamic
source regression additionally covers independent and cross-owner transactions,
candidate-at-entry guards, actual state/history rollback and native sticky
failure recovery. Separate generated Method `@system` tests exercise direct
body checks/observations, repeated calls, ordered identities and failed-epoch
publication protection. Module-root probes and prior checkpoints do not replace
that System evidence or certify later candidates.

Within one immutable check-plan invocation, `SampledAdmissionValidation` shares
complete definition-local boundaries and successful Rule prefix proofs across
catalog and wiring checks. Keys preserve exact definitions and full bindings;
each query still parses the actual Rule. Actual instance routes, physical domains,
private uses and each distinct root remain independently checked. Changed IR
requires a new context; reuse does not change verification limits or admission.

Source units can publish these typed operations and their declaration-only
interfaces. Callable-body assert/log/report, including statement-arm effects,
reuse the existing expect/observe
operations, original source occurrence/span and closed ordered summary variants.
They cannot supply final CheckID/ObservationID. Shared spec and provenance validators
serve definitions and interfaces; provider body rederivation remains authoritative.
State analysis now retains explicit body-check and observation records with their
original bound SSA values, invocation frames, source metadata and operand-derived
validity prefixes and source paths. Assertions create no guards or state versions.
The authored path must be proven true; MLIR derives the separate structural
execution path. False or unknown assertion conditions remain records.
The lowerer saves original statement-time operands, emits the six-field sampled
inventory and direct terminals, and authenticates their exact layout, identities,
metadata and event order against the original plan. The final verifier proves
final-fire/selected-arm paths, exact private terminal operands and actual
owner/domain routes. Both proofs precede replacement.

The final-only `ac.sampled_admission` attribute has exactly six fields:
`clock_capture`, `reset_capture`, `fire_result`, `controls`, `body_checks` and
`observations`. Tagged `controls` replace the old `guards` field: each entry has
`kind` (`callable_guard` or `branch_select`), `id`, `invocation`, `predecessor`
and `path`. Body checks and observations also carry `path`; a path is empty or
references an earlier selection and its arm polarity. Old shapes fail closed.
An unselected control bypasses admission; a selected guard requires known one,
whereas a reached effect selector requires known zero or known one. Effect
activation is final transaction fire AND its selected path. Raw state-write
intent keeps its four-state meaning and remains separate from admission.
See [conditional-effect contracts](../rfcs/serial-rule-method/conditional-effects.md)
for exact schemas, slots, private routes, budgets and acceptance obligations, and
[body-effect contracts](../rfcs/serial-rule-method/sampled-body-effects.md)
for the preceding straight-line slice.
Consumer compilation reads the interfaces, without loading provider
Python or Method bodies. Native final link lowers calls through ordinary
static instances with bounded whole-Bits branches and statement-arm calls/effects,
a shared actual clock/reset domain and unordered writers admitted only through
disjoint footprints or proven grant exclusivity. Ordinary results escaping an outer Rule require total admission over
reachable controls; statically unreachable controls do not prevent totality.
All arms still undergo structural/type/closure checks. A reachable effect
selector whose knownness is unproved requires an outer `-> None` Rule; this
does not prohibit using Method results within the transaction or exempt it from
sampling.
Final verification and emission reject any residual unlowered effects.

Cross-instance lowering preserves the original Module definitions and storage.
Definition-relative routing exports old Q and lexical SSA and carries candidate
D/E back through ordinary Instance ports. Shared final-only `ModulePortLayout`
validation distinguishes the original physical prefix from appended internal
ports. The selected root exposes only the original prefix and binds internal
inputs to known zero; an ordinary child binds the complete signature. Source
units/imports cannot supply this final-only authority. A definition needing new
ports cannot also be used by a Collection in this slice, and transaction writer
summaries cannot cross Collection; unaffected Collections keep their contracts.

The same Dialect analysis exposes a separately fallible direct transaction
summary and structural/body comparison APIs. They retain ordered effects,
source type constraints and direct instance references, with explicit unknown
dependencies. Body definitions and imported rows share one receiver resolver and
one call/instance closure and totality analysis. Registry admission validates
canonical providers and explicit dependencies; pair validation rederives every
published module and rejects missing provider bodies. See the
[summary contract](../rfcs/serial-rule-method/publication-summary.md) for fields,
scopes and authority obligations.

Receiver resolution shares fully verified declaration headers and direct-instance
inventories within one immutable analysis invocation. Each actual call still
checks its path, provider, parameter/type bindings and resource direction. The
independent lowering proof constructs its own receiver context and SSA identity
index from the original IR; it never accepts the producer's cached result as
proof. Contexts do not survive IR mutation or cross analysis/proof invocations.

Static Module reference formals publish their nominal callee and authored
argument position separately from physical data inputs. Instance bindings retain
canonical allocation occurrences or a forwarded reference formal. Calls through
that declared interface do not grant access to private descendants. Reference
semantics retain their existing schema marker and exact body/interface checks.
Unused reference formals still require this transaction interface contract.

Local autonomous registrations use their real FunctionDef occurrence; explicit
global-template bindings use their real Call occurrence. The private transparent
entry retains exact capture forwarding and public-result authentication. Source
ordering metadata is rejected rather than republished: neither native attributes
nor a loaded anchor can restore cross-Rule candidate forwarding.

A definition with unbound reference formals remains an authenticated source
template until an ordinary Module actually allocates it. Link validates all
supplied source contracts, including lexical reference authority, then excludes
only reference templates with no allocation path from any closed ordinary
Module definition. The input source units and their published interfaces remain
unchanged. Unused ordinary definitions retain their existing checks. Selecting
an unbound reference template itself as the link root is rejected.

Link resolves these bindings against actual allocation occurrences. Connected
transactions route at their common ordinary ancestor without cloning state or
storing a top-specific absolute path in a shared definition. The registration
identity includes its lexical allocation path. Public Rule results and their
whole-transaction availability return through compiler-owned input pairs to
their original consumers. Both source authentication and independent routed
verification check those connections. Source references and callable contracts
cannot remain as inert annotations in routed or final hardware.

Before transaction planning, link removes exact-type identity extracts and
pools equal literal constants used exclusively by same-block aggregate
constructors. Source units are authenticated before this normalization and are
not modified. Local pure helper completion uses the same predicates; imported
helper snapshots retain their published authority. Physical domain connections,
state initializers, direct observations and effectful operations are outside
this compaction boundary.

Native module imports require an explicit `semantic_kind`. Hardware imports
carry `dependency_summary`; transaction imports carry `transaction_summary`.
The two summaries are mutually exclusive, and transaction imports cannot claim
primitive behavior. Untagged imports are rejected. Hardware dependency analysis
rejects transaction imports throughout the actual instance closure, including
result-free children; final package checking also rejects unused transaction
imports. Publication alone does not establish hardware execution.

FIFO Modules use canonical hardware imports and ordinary `ac.instance`
allocations. Their native `push`/`pop`/`peek` contracts terminate ordinary Method
resolution without an invented body or invocation frame. Published instance rows
retain logical payload and raw-direction binding facts; configuration is derived
from the canonical callee and ordinary parameters. The existing Queue access
plan, source replay and final wiring proof use that same actual instance identity.
Final hardware contains native FIFO instances, not dedicated Queue operations.
Both emitters continue to use the existing FIFO kernels.

Source compilation defers the hardware-only record simplifier for packages
retaining transaction semantics. The existing `--source-import-out` diagnostic
still denotes lowered hardware and rejects these packages; published source
bodies retain their actual typed IR. Link checks complete source-unit authority,
then applies the common transaction lowerer. It rechecks canonical primitive
imports with the admitted registry; native transformation separately validates
their hardware schema. Each admitted scalar state becomes one compiler-selected
DFF or DFFE with original clock/reset/init; Table states remain element
Collections. Candidate D values come from isolated pure Rules. All
staged hardware checks succeed before the package becomes final.

The explicit `pycircuit-opt --ac-analyze-transaction-state-ssa` pass preserves
its input IR. Every independent outer transaction starts from old Q. Registration
order does not expose another transaction's candidates, and `after` metadata is
rejected. Nested Method and source-global template calls
share that transaction's candidate versions while keeping ordinary SSA values
as snapshots. A bounded branch forks the same incoming data/raw-intent pair into
both arms and joins both components with the original four-state selector.
Missing writes inherit the branch-entry pair; identity writes remain in the
writer inventory. Branch results admit Bits, nominal Enum and finite acyclic
Structs with Bits/Enum/Struct fields. Changed nominal arms require identical
nominal types; unchanged Table-containing captures retain their existing bypass.
Local Attribute-only field assignments reconstruct ordinary Struct snapshots,
including subtrees, without changing saved aliases or persistent owners. The
root retains its nominal binding; field replacements use declared field types.
Table-containing roots and indexed/slice/annotated/augmented targets reject.
Common lowering projects fields, selects Bits leaves and Enum raw carriers, then
reconstructs Structs. Enum reconstruction leaves its generated membership result
unused, preserving invalid/X/Z payloads without a new fault. Source replay
authenticates the complete ordered graph and every intermediate before the
independent final proof; the seven-field branch summary and its three-field
result rows are unchanged. The native analysis requires actual Method bodies,
proven-true authored effect paths and paired clock/reset wire identity. It tracks source
paths and ordered guard/selection prefixes. A Method result becomes available at
callee exit on its defining path even if its payload aliases a literal, capture
or earlier value. Only verified branch joins lift arm values to the parent path.
False or unknown guards remain explicit obligations for sampled lowering and
checks. Calls/effects make all enclosing selectors require knownness; pure
branches retain four-state joins. Unsupported predicate types, calls/effects in
pure-expression positions, effectful loops, early returns, partial or aggregate
state, changed Table-containing local joins, resources, multiple outer writers and
unproved domains reject this analysis, including in constant-false arms. No
plan is published if any transaction fails.

New nominal closure/metadata traversal, structural-container allocation,
materialization and proof costs are reserved before use under existing limits.
The inherited arbitrary-precision arithmetic evaluator capacity policy remains
OPEN; these debits do not establish full evaluator bounds or close
`METHOD-ANALYSIS-BOUNDS`.

The analysis alone is not execution evidence; the bounded lowerer's public
C++/RTL execution and the broader extension have separate acceptance scopes.

For exact stage evidence, the native linker accepts paired
`--transaction-input-out PATH` and `--transaction-output-out PATH` in final-link
mode. It captures the actual merged input after preanalysis and the same
lowering pass's verified output. Both paths must be fresh ordinary files,
distinct from inputs, final output and owner report. Failure removes files
created by that invocation. The optional library `SourceLinkStages` output is
updated only on full success. These diagnostics add no Python public CLI or
source authority. Replaying the same body/header bytes, SourceOwner order, top
and linker must reproduce the public final byte-for-byte; the after-stage
snapshot equals that final serialization. Both emitters still use the public
final artifact.

Importer-local signatures are ordinary declaration attributes. They are not
temporary published imports and do not acquire dependency authority. The
completed real module is still verified before replacing the captured source
or publishing outputs.

Record simplification preserves the declared result type of every projection.
If an equivalent aggregate carries different source provenance and no exactly
typed replacement exists, the pass retains the verified projection. Fixed-bit
identity extracts keep their existing provenance handling; aggregate types are
not rewritten merely to enable an optimization.

C++ Work emission can materialize a proven constant Table field plane once in
a capture-free, function-local `static const` initializer. The existing emitter
constructs its exact type and layout; it does not introduce another constant
interpreter or change the final IR. Eligibility follows individual fields through
literal construction, projection and supported fixed conversions. A pure scalar computation whose inputs are all proven constant can also be
initialized once. Inputs and state remain dynamic. A dynamic row
keeps the entire selected field plane dynamic. Reset and Verilog use their
existing paths, and unknown indices retain their four-state behavior.

The immutable object is shared only within its generated static site and C++
template specialization. Its host lifetime extends to process exit; generated
code measurements must include first-use initialization and resident memory,
as well as repeated simulation time. This representation adds no hardware state
or source API.

## Large C++ evaluation functions

C++ emission preserves the verified field evaluation order while outlining
large `Work()` bodies into ordered, non-inlined helpers. Each emitted module
definition uses the same policy, including children whose computations are
evaluated through an ancestor. Parallel task eligibility does not decide whether
the remaining ordered computation can be split into functions.

`Work()` bodies up to 256 KiB of generated C++ remain a single function with
local temporaries and function-local immutable scalar constants. Larger bodies
use a typed work frame per module instance and evaluation path. The first call
allocates the frame and initializes its constant planes. Later calls reuse the
storage and compute fresh dynamic values. An instance that executes both the
known-value and four-state paths retains both frames until destruction.
Initialization and evaluation use grouped helpers with bounded fanout.

When emitting an outlined body, the compiler identifies shared scalar producers
after forwarding ports and fields. It materializes shared results and can inline
small single-use expressions into their consumers. An extract consuming a
logical right shift can read its requested bit window directly, preserving the
shift's zero fill and the unknown or high-impedance states of selected bits.

Immutable constant planes retain their static lifetime. The original check,
observation, exception/discard and whole-System commit boundaries are unchanged;
helper calls do not advance time or transfer state.

Once outlining is active, each helper targets 8 KiB of generated C++.
Splits fall between complete generated statement groups. An indivisible group
can exceed the target, and the generated comment reports the largest group size.
There is no promise that a source-byte target equals a particular machine-code
size or that every target linker can accept an arbitrary design. The CodeGen
gate exercises deep splitting, optimized helper boundaries, aggregate X/Z
transport, state timing and failed-check rollback.

## Common Python statement lowering

`LowerPythonSource` shares local binding and branch semantics across ordinary
Module/helper statements and Rule/Method transactions. The surrounding dispatcher
still owns declarations, persistent state, instance construction, registration,
call eligibility and transaction effects. Capture remains syntax transport;
neither capture nor a backend supplies an alternate interpretation.

`prepareLocalAssignment` resolves the destination contract before
`lowerLocalAssignment` lowers the RHS with its existing contextual type.
`bindLocalValues` converts all results before publishing any destination.
Producer-specific wrappers retain their argument, result-shape and protected-name
checks; sharing a binder does not admit general
tuple expressions or multi-result helpers.

Typed callable arguments use the callee's declared boundary and preserve source
evaluation order, including deferred owner references. Helper arguments retain
their existing context-free expression evaluation followed by boundary and exact
representation checks. Instance allocation and callable invocation remain
separate operations; sharing conversion or result publication does not create a
new instance or change the callee's state identity.

The existing context differences are deliberate preservation boundaries for this
refactor. Ordinary locals retain an inferred binding boundary and use it to
contextualize later assignments. A straight-line transaction assignment does not
infer a new boundary for an unannotated local; a later unannotated right-hand
expression is converted to an existing boundary after lowering. Transaction
branch entry seeds boundaries for its incoming values. Ordinary repeated
annotations must agree with an existing declared boundary, while transaction
annotations cannot redeclare a bound local. Module annotations still declare
persistent storage at their owning entry.

`ifStatement` coordinates branch environments; `joinBranches` owns declaration,
definite-assignment and value-join checks. Ordinary branches retain four-state
value selection. Transaction branches retain `SourceBranchOp` regions, ordered
effects, unknown-selector checks and
write intent. A missing assignment inherits the incoming value; saved aliases
remain statement-time snapshots. Returns, loop admission and specialized effects
remain the responsibility of their enclosing statement dispatcher. `HelperScope`
restores helper lexical, control and effect contexts on every exit.

Numeric facts share query/record operations and `mapValueFacts`. Equivalent SSA
copies and captures inherit existing source kind, interval, closed constant and
fixed/mathematical classification; they do not infer a missing interval from the
carrier width. A join computes its facts from the prepared arms. Declaration
typing remains a separate source of range authority, and nominal Enum values do
not acquire numeric facts. Helper expansion retains its existing fact-pruning
policy and source provenance. Observation lowering keeps the contextual type
query needed for current admission, lowers each expression once and publishes
the actual yielded SSA type.

`TypedAccessPath` contains the named root, ordered field/index steps, declaration
types and source sites. Resolving the path does
not evaluate its indices. Reads and assignments bind index SSA at their existing
evaluation point; assignment evaluates the RHS before its target indices. Local
updates reconstruct immutable aggregates, while state and formal writes emit
their existing effects and derive selectors from the same path. Table indexed
field writes retain the masked update operation, and formal proposals retain
projection witnesses. General expression roots and slices keep their specialized
read admission; selected writes still permit only the existing single Table
index forms.

These internal facilities do not extend callback helper calls, helper result
shapes, aggregate indexing, early returns or loop forms. Admission changes remain
separate follow-up work under issue #375; analysis capacity work under #374 is
also separate. The [language reference](../reference/language.md) remains the
authority for supported source forms.

## Compile and link

Compile each source independently. Consumers use published interfaces through
`-I`; link receives the complete explicit unit closure. For a two-source design:

```bash
mkdir -p .pycircuit_out/units
pycircuit compile -c src/child.py --source-root src \
  --package-prefix demo -o .pycircuit_out/units/child
pycircuit compile -c src/top.py --source-root src \
  --package-prefix demo -I .pycircuit_out/units/child \
  -o .pycircuit_out/units/top
pycircuit link .pycircuit_out/units/child .pycircuit_out/units/top \
  --top demo.top.Top -o .pycircuit_out/design_top.ac
pycircuit emit .pycircuit_out/design_top.ac --target cpp \
  -o .pycircuit_out/cpp
pycircuit emit .pycircuit_out/design_top.ac --target verilog \
  -o .pycircuit_out/verilog
```

To preserve the routed boundary before physical refinement, use the same explicit
unit closure with `--target anchor -o ANCHOR_DIR`. The resulting
[saved anchor](../architecture/saved-anchor.md) contains a versioned graph,
separate exact definition specs/bodies and retained source interfaces. After the
original sources and units are removed, `pycircuit link --from-anchor ANCHOR_DIR
--verify-only` checks it without routing or refinement. `pycircuit link
--from-anchor ANCHOR_DIR --target final -o FINAL.ac` explicitly refines that
verified graph. Reload cannot override its root, parameters or reset policy.
It reuses the existing publisher for outputs and accepts portable artifact-only
copies through a bounded stable snapshot.

Generated CMake builds source-owned `pycircuit_modules` against the Runtime
component. Host drivers use the typed `pyc_dut` and shared SystemRunner, supply
inputs and explicit clock/reset levels, and set a finite run limit. Work reads
old state; successful whole-system checking precedes Xfer commit.

## Scope and verification

The [language reference](../reference/language.md) defines current admission and
unsupported constructs. The [frontend guide](agent-frontend-guide.md) describes
source authoring. CompilerDev requires exact LLVM/MLIR 22.1.8; Runtime-only
consumers use `find_package(pycircuit CONFIG REQUIRED COMPONENTS Runtime)` and
`pycircuit::pyc6_runtime` without LLVM discovery.

The current example catalog includes retained supported designs. Incomplete
historical examples and API drafts were removed at the user's delivery cutoff
on 2026-10-07; removal does not establish their implementation or verification.
Historical planning and logs remain local ignored records and in Git history.
They are not dependencies of examples, API tests or documentation builds.

Use [testing and gates](testing-and-gates.md) for short validation and nightly
coverage. Preserve source-import IR, transformed IR and both backend outputs
through existing manifests when running compiler validation. Long oracle,
coverage and platform matrices are scheduled separately; omitted runs must be
reported as not run.

For retained gate evidence, the native source-unit harness accepts an optional
`--source-import-out PATH`. It saves the complete hardware IR after source
lowering and before record-wire simplification from that same successful
pipeline run. The destination must be fresh; existing files and aliases to
inputs or other outputs are rejected. A failed compilation or output write does
not keep this invocation's diagnostic file. Ordinary native outputs retain
their sequential write behavior; this is not a multi-file transaction.

Keep this diagnostic file outside the published source-unit directory. It
carries no interface or provider authority. When generated through a native reproduction
for evidence, bind its capture, headers, owner, tool and command, and compare
the reproduced body/interface with the public compilation before associating
its stages. The public compile/link/emit route is unchanged.

## Stateless numeric provider composition

The [functional numeric examples](https://github.com/jiale-wangOwO/pyCircuit/blob/codex/functional-source-units/examples/functional_float/README.md)
place typed sequential intermediates in ordinary functions and expose a thin
`@ac.module` entry that returns the complete result/status response. For
example, `float_round_integral.py` composes independently published integer
rounding and integer-to-float function bodies. Compile the provider interfaces
first and pass the complete body closure to link; emit both targets from that
same final artifact. The example driver records this route explicitly.

An annotated variable declared directly in a `@ac.module` body is a
module-owned variable and requires its specified static initializer. Use an
ordinary function's typed SSA intermediates for stateless numeric calculation;
a dynamic module-variable initializer is not a temporary-value workaround.
Result availability and numeric flags remain part of each declared algorithm
response. An ISA or architectural consumer owns source lifetime, type/layout
admission, state commit and memory effects rather than encoding those concerns
into the public arithmetic provider.

## Retired routes

CycleAwareSignal/JIT, structural builders, Agentic Circuit/QueueGraph, `acc.py`,
`acc`, and `pycc` are retired. They are not aliases or fallback implementations.

## Reusable computation with a stateful consumer

The [functional word-state example](https://github.com/jiale-wangOwO/pyCircuit/blob/codex/functional-source-units/examples/functional_float/README.md#composing-a-response-with-owned-state)
shows an imported numeric source unit feeding one Rule over module-owned
variables. The result is a typed snapshot of committed value/count/status;
it is not the speculative candidate of the current Work. Keep the response's
request-domain policy explicit: the example's inactive request holds all state,
while an active rejected word request only records its sticky rejection. IEEE
invalid numerical outcomes and unknown/unavailable wires remain different
contracts. A valid/invalid wrapper must not turn an unavailable computation
into zero or discard a defined floating NaN/status outcome.

Both target artifacts come from the verified linked closure. The registered
System example uses the common generated runner, complete checks before Xfer,
and strict sampled domains; authors do not tie off commit controls or insert
clock/reset pins in their computational model. The eight-snapshot native1/2
and RTL check is public and independently reproducible with the installed SDK.
It does not require the private SSM adapter or certify unrelated runtime gates.
