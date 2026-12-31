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

## Publishing final HWIR from ACIR

```sh
pycircuit compile -c src/counter.py --source-root src --package-prefix demo -o units/counter
pycircuit link units/counter --top demo.counter.Counter -o counter.ac
pycircuit emit counter.ac --target cpp -o cpp
pycircuit emit counter.ac --target verilog -o rtl
```

The compiler publishes the source body as `.acir`, its interface as
`.interface.acir`, and its `unit.json` receipt with kind `pycircuit-acir-unit`.
Link verifies the explicit ACIR closure, builds GFIR, refines it to HWIR and
atomically publishes the final file. Use `--target gfir` to save the linked
program as a directory containing `design.gfir.mlir` and a `gfir.json` manifest
with kind `pycircuit-gfir`.

```sh
pycircuit link --from-gfir gfir --verify-only
pycircuit link --from-gfir gfir --target final -o counter.ac
```

Both commands verify a private snapshot of the closed GFIR directory. They can
read a published directory or a portable copy of its two files. The final mode
builds HWIR directly from that directory. Recompile source units and relink
when upgrading from the previous source-unit or GFIR manifest format.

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

The compiler supports the `clocked_fixedpoint_v1` memory adapter in
both strategies. It checks the complete state witness and the closed clock
domain in GFIR. The request adapter accepts the declared single-worker
FIFO profile with II 1 or II 2. Its timing view preserves the authored transport.
Its functional view invokes the same worker once per enabled request and retains
the original architectural state and snapshot. Both views use the existing
`run --execution … --model … --inputs …` interface.

## Ownership through the compiler

The public commands separate source publication, linking and emission. Each
stage checks its input before publishing outputs; neither backend recaptures
Python or infers a different hardware meaning.

The separately versioned [transactional resource IR](transactional-resource-ir.md)
currently supports structural verification through `pycircuit-opt` only. Its
`unlinked`/`linked` stages are not source units or executable hardware; the
ACIR, GFIR and final HWIR publication boundaries reject them.

| Stage | Existing owner | Responsibility |
| --- | --- | --- |
| Capture | `_source_capture.py`, `_source_transport.py` | Read a stable source snapshot, parse Python syntax and serialize the existing private AST transport. Design functions are never executed. |
| Compile and publish | `_source_compile.py`, `SourceUnit.cpp` | Invoke native source lowering, verify the resulting body/interface pair and atomically publish the unit, interfaces and dependency metadata. |
| Type source | `PythonImportRecords.cpp`, `StructuredSourceModule.inc` | Resolve providers and bindings, infer hardware types, and construct ACIR Rules, Methods, state and control. |
| Verify source ownership | `SourceHeaderRegistry`, `StructuredLink.cpp` | Check provider declarations, imports and body/interface agreement. |
| Link | `_driver.py`, `linkStructuredUnits` | Verify the explicit ACIR closure, resolve actual instances and parameter bindings, and select the root in GFIR. |
| Verify GFIR | `GFIRStructured` | Check types, instance identity, state ownership, ordered control and value availability. |
| Refine hardware | `GFIRToHWIR`, `gfir-to-hwir` | Materialize physical state, pins and check witnesses, then verify the detached final. |
| Common analysis | `ACIRAnalysis`, `HWIRValidation` | Share packed widths, field layouts, dependency and scheduling facts across both backends. |
| Emit | `_emit.py`, `compiler/tools/emit.cpp`, existing target definition emitters | Consume the same verified final snapshot and realize C++ field planes or packed Verilog values. Retain source-owned output inventories and generated CMake metadata. |
| Execute | `pyc6_runtime`, `SystemRunner`, `SimSystem` | Work observes old state. Complete whole-system Precheck/Precommit before any root Xfer; failure discards proposals. |

The [compiler pipeline](../architecture/compiler-pipeline.md#ir-stages-and-library-boundaries)
maps ACIR, GFIR and final HWIR to their libraries.
Public `gfir` and `final` targets select GFIR and HWIR respectively.

## Emit C++ and Verilog from verified HWIR

For a saved GFIR package, use `pycircuit link --from-gfir` as shown above to
produce the final HWIR file. Pass that file to `pycircuit emit` for either
target. The public driver accepts final HWIR only. The independent
`gfir-compact-history-state` and `gfir-project-fields` passes remain available
for inspecting GFIR transformations.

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
native linker. The specialized hardware types and state encode the selected
actuals.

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

For ordinary single-domain register and native FIFO hierarchies, `emit --target verilog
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
failure and commit policy. Verified FIFO Rule controls use the same admission
conditions as the final HWIR, including the queue's declared ready policy.
FIFO transfers and state writes share the root commit decision. Unsupported
resources and source effects retain the managed execution requirement. See
[physical export](physical-rtl-export.md) for the precise timing and verification
policy.

Likewise, a pure region's admitted operations must be supported by both target
emitters. Nested Table construction and mapping inside an existing TableMap
use that operation's checked region and field-sensitive emission. TableMatch
retains its scalar predicate boundary until equivalent target support is
implemented and independently verified. Backend failures must not become a
fallback implementation or a second semantic path.

### Experimental: link that keeps module references

`pycircuit-link --preserve-hierarchy` links the same Source ACIR units into a
package that keeps every selected definition, the Method bodies and the order
of the calls in them. A module then borrows an instance through a reference
formal (`ref_formals`: a name and the one definition it accepts) instead of
receiving a handle; the formal is not part of the function type. Each
`gfir.instance` binds the formals of its callee in `ref_actuals`, either to an
instance the same module declares (`local_instance`) or to a formal of that
module (`forwarded_formal`). A Rule body calls a borrowed instance with
`gfir.call ref(@formal)["method"]`. The references are bound from the root
down through the instances it owns, so two formals that an occurrence binds
to one instance name that instance. A cycle of references is refused by the
path of the instances it runs through.

The package carries `gfir.hierarchy = 1 : i64`. The link re-reads it from its
own text before publishing it, and `--verify-only --design`, `--gfir-verify`
and the emitter run the same binding check on the file. The option cannot be
combined with `--verify-only` or `--target final`. Hardware lowering refuses a
package with the flag. Link again without the option to use it. The front-end
refuses a reference stored as state. The link refuses a reference selected at
run time or passed as data, and a reference whose target takes integer
parameters. An empty `ref_formals` or `ref_actuals` list binds nothing,
as an absent one does.
The hierarchy link checks writes on instances reachable from the selected
root. An unrelated module in the same input units is still subject to source
and declaration checks, but its writers do not take part in this design.
Selecting that module as the root checks its writes in GFIR. The default
hardware link retains its additional write checks for unselected modules.

A Method can capture graph values of its own Module in both its guard and
body. In `gfir.method @send(%data: !byte)[%b = %busy : !bit] -> ()`, only
`%data` is a call argument. The link preserves the binding from the local
argument `%b` to the receiver's `%busy`. A call through a module reference
uses the actual instance bound to that reference. The scheduler orders the
captured computation before the calling Rule, including for nested calls.
Captures read the scheduled graph value. Ordered state reads in the same
Method still observe earlier writes in the transaction. A guard applies
only when control reaches the call.

Use `pycircuit-opt design.gfir.mlir --gfir-print-transactions -o /dev/null`
to inspect a verified hierarchy package. The report on standard error groups
ordered accesses by the outer Rule and resolves Method calls through both
owned and borrowed instances. Local Queue requests retain their actual owner
and direction. The report does not evaluate a queue schedule.

Use the native tool to inspect the serial Work plan of a hierarchy package.

```sh
pycircuit-emit design.gfir.mlir --input-stage gfir --target cpp --format schedule
```

The verifier binds each Queue access to an actual instance and the calling
Rule. It requires a proof of exclusion for competing requests on the same
physical port. A downstream-pop push can use an earlier pop in that Rule
or a different Rule's accepted pop. The latter introduces an unconditional
consumer-to-producer ordering edge, even on a conditional path. A cycle
is diagnosed before emission. Local occupancy only uses space at cycle
start. The report shows the potential requests and their conditions.
Actual requests depend on the executed path and final Rule enable.

The C++ backend groups linear chains within one instance. Every instance of
the same definition uses the finest required segment boundaries. Each
printed work group is executed once, in order, with collection of requests
after the final group. Multiple reasons for an edge count as one neighbor.

The hierarchy analysis binds ordinary arguments in declaration order,
skipping writable formals supplied by bindings. Trailing index operands
belong to those bindings. Each branch starts with the same incoming state
versions. A read with a single preceding write names its step as
`candidate=N`. A read after paths with different versions meet reports
`candidate=merged`. This marks an unresolved dependency, not a chosen
writer. A captured state predicate identifies its owning instance and state.

Two writes through aliases in one Rule share one transaction. Different
Rules may write the same scalar if their write conditions are provably
exclusive. The hierarchy verifier recognizes opposite polarities of a
shared pre-state bit, including conditions on individual writes. It
conservatively rejects unresolved overlaps. Declaration order gives no
priority. A later guard can disqualify all effects of a transaction.

### Scheduled C++ directly from structured GFIR

Use the native tools to link with preserved hierarchy and emit a project.
For both System and Module roots, start from the same Source ACIR units.

```sh
pycircuit-link --body UNIT.acir --header UNIT.interface.acir --top TOP \
  --preserve-hierarchy --output GFIR_DIR
pycircuit-emit GFIR_DIR/design.gfir.mlir --input-stage gfir --target cpp > behavioral.json
```

A default link may have already rewritten Method boundaries and bindings.
Relink the original units with `--preserve-hierarchy` for behavioral C++.
Adding a marker to an existing package cannot restore those facts. The
default link still feeds hardware lowering. The public Python driver
continues to publish final HWIR targets.

`Target/Common` provides names, source metadata, file registration and JSON
helpers. `Target/GFIRToCpp` projects the verified schedule into a pair of
`.hpp` and `.cpp` files per definition. One support header carries shared
types and the observation interface. The JSON groups files by source owner
and lists implementations in `compile_order`, children before parents,
followed by the system adapter. The Python publisher and
`tests/compiler/lit/CodeGen/Inputs/unpack_bundle.py` accept these groups
as well as legacy pairs. The unpacker writes `sources.rsp` for compilation.
`--format source` concatenates the same model into one translation unit.
The driver stays separate. The System driver accepts `--cycles`, `--events`
and `--workers 1`.

A Rule can invoke a Method through a statically
bound module reference. The generated Work passes references and private
candidate slots to the callee. A read in the same transaction can see an
earlier write. Other Rules see the state at the start of the cycle. A failed
guard suppresses that Rule's results, observations and writes together.
Xfer visits each owning instance once and commits only written slots of
admitted Rules. Aliases own no storage.

All modules use the same Work plan, including scalar designs without Queues.
The owning module keeps a typed `SimQueue` ring. Each transaction stages its
payload and pop credit. Final enable publishes credit to subsequent Rules.
After the last segment, collection prepares every active Queue once, including
idle delayed queues on that clock. A failed check discards the entire evaluation.
Only Xfer changes the visible heads, delay and committed state. Scheduled C++
supports two-state data, assertions and non-repeating Rule logs with scalar
payloads up to 64 bits.

[Rate-driven Systems](../reference/language.md#multiple-clock-domains-in-behavioral-c)
require the preserved hierarchy workflow above. Each driver step selects
the earliest rising edges using exact clock ratios. `--cycles` counts distinct
edge times, so simultaneous edges consume one step. Only the selected subtrees
run Work, collection and Xfer. The System commits shared AsyncFIFO requests
and advances time once after all checks pass. Discard leaves the same edges
pending for retry. Reset clears the FIFOs and restarts the schedule at zero.

Transactional `sync_mem` has one request port and one masked write port.
Rules and Methods may access it through the owning instance. Hierarchy
analysis must prove that two operations on the same port are exclusive,
even when both occur in one Rule. Multiple `result()` calls can share the
committed response. A reached call without a response blocks its outer
Rule, including earlier proposals through other instances.

At Xfer, each `SimMemory` samples the requested row before applying the
accepted byte write. The response is visible to the next Work and expires
at the second consecutive idle Xfer. Discard preserves the response age.
Reset invalidates the response and retains storage. The scheduled emitter
does not yet support raw Memory pins, `sync_mem_dp`, asynchronous `byte_mem`
or writable Method formals.

Both root kinds use the same generated session, root adapter, observation
slots and commit checks. A closed System uses the generated command-line
driver. A Module supplies `pycircuit_system.hpp` for an external C++ driver.
Its `pyc_dut::Inputs` contains only business inputs. The generated GFIR
clock and reset describe a single domain and have no input wires here.

1. Construct `pyc_dut dut`, call `dut.system().Build()` once and check for
   the `Built` state, then call `dut.system().Reset()` to initialize cycle zero.
2. Call `dut.drive(inputs)` and `dut.system().Step()` once per cycle. On
   `SimStepResult::Running`, `dut.sample()` returns the outputs computed
   from the cycle's inputs and pre-commit state. An unavailable Rule result
   yields an unknown output wire. Unknown input bits fail evaluation.
3. To inspect outputs before committing, use `Evaluate()`, `sample()` and
   `Commit()` in place of `Step()`. Check both results. A pending evaluation
   freezes the inputs. `Discard()` cancels it without advancing time or
   publishing events. Only a successful commit publishes the new sample
   and the log records in `dut.observations().Events()`. `dut.metadata()`
   identifies the observation sites.
4. Use `ResetCycle()` between steps for a synchronous reset that consumes
   one cycle and invalidates the last output sample. `Reset()` restarts
   the run at cycle zero. Neither operation runs the normal Rule bodies.

The scheduled path interns concrete Bits, named Enums, Structs and rank-one
Tables, including nested element types. Preserved ordered updates can use
`gfir.struct.update` to name a field path while keeping the old SSA value.
The shared analysis verifies the pair `gfir.table_kind` and
`gfir.table_pattern` when present. Use `--gfir-classify-tables` in
`pycircuit-opt` to regenerate the pair after changing a producer.
Views can remap a row index directly. A proven history shift uses a single
ring. Other state Tables keep per-Rule pending updates on the owning instance.
An earlier SSA snapshot excludes later edits, even within the same Rule.
Writes from separate Rules must be provably exclusive or disjoint. Unknown
aliasing on the same field is diagnosed before scheduling.

Same-cycle Rule results impose dependencies even when their values come
from committed state and no Queue is present. Inspect the schedule to
check producer-before-consumer order across instance boundaries.

Module names and namespaces use the shared identifier rules. The backend
checks conflicts with generated members and header macros after spelling the
C++ identifiers. A Rule name that would be a macro on its own is safe when
the generated C++ only uses it with a prefix. The split-file tests exercise
project layout, independent header compilation, arithmetic, name collisions,
cycle events and consistency with the single translation unit.

## Historical routed compiler notes

This section records the retired compiler and its legacy diagnostic options.
The active workflow and its supported entrypoints are above. The final HWIR
and runtime contracts are described in the
[language reference](../reference/language.md) and
[simulation architecture](../architecture/simulation.md).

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

Use `--target gfir -o GFIR_DIR` to save the linked program before physical
refinement. After removing the original sources and ACIR units, check the
directory with `pycircuit link --from-gfir GFIR_DIR --verify-only` or refine it
with `pycircuit link --from-gfir GFIR_DIR --target final -o FINAL.ac`.
The manifest, exact design digest and source-owner inventory are checked on
reload. See the [legacy migration notes](../architecture/saved-anchor.md#legacy-artifact-migration)
for existing Source ACIR and Routed GFIR files.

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

Use the published ACIR body, the optional GFIR directory and the
verified final file to compare stages. Retain the selected top, root actuals
and source-unit receipts with the comparison.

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
