# Saved routed anchors

## Legacy artifact migration

This page records the retired Routed GFIR format. Current tools publish and
read [Structured GFIR](../development/source-unit-workflow.md#publishing-final-hwir-from-sac).
When Python is available, compile the sources again to SAC and link them with
the current SDK. When only a routed anchor survives, use the SDK that created
it in a separate environment to verify the saved directory and refine it to
final HWIR. Current backends can read a final package if it passes their
hardware verifier. The commands below apply to the legacy SDK.

A saved anchor is a self-contained, configuration-bound routed graph. It can be
verified or refined after the Python sources and original source units have been
removed. Reload reads the saved definitions; it does not capture Python, resolve
implicit providers or repeat transaction routing.

```bash
pycircuit link units/child units/top --top demo.top.Top --target anchor -o anchor
pycircuit link --from-anchor anchor --verify-only
pycircuit link --from-anchor anchor --target final -o design.ac
pycircuit emit design.ac --target cpp -o cpp
pycircuit emit design.ac --target verilog -o rtl
```

Ordinary source link still defaults to `--target final`. An anchor reload cannot
take source units, a new top, parameter overrides or reset-policy overrides.
Verification accepts no output or transformation options. Both emitters continue
to consume one verified final artifact. Direct high-level C++ emission and extern
implementation bindings have separate contracts and are not provided here.

## Stored authority

An anchor directory contains only its canonical `anchor.json` manifest and the
payload files listed there:

| Path | Contents |
| --- | --- |
| `graph.ac` | Package and root policy, nominal declarations, primitive and ordinary extern declarations; no executable Module bodies. |
| `definitions/<variant-id>/spec.ac` | Exact inherent properties and discardable declaration attributes. |
| `definitions/<variant-id>/body.ac` | One normalized routed Module definition, including typed SSA and source locations. |
| `sources/<owner-id>.interface.ac` | Original admitted source interface retained for provenance. |

Only the selected root's semantic definition closure is indexed. Multiple
occurrences share an immutable definition but retain independent storage and
allocation identity. Variants are scoped to the complete routed graph: new
caller demands can produce different signatures and variant identities without
changing the source publications. No universal ABI across arbitrary callers is
promised.

Each indexed definition identifies its source owner, exact spec/body digests and
direct semantic dependencies. Native loading follows the actual root closure,
parses each required body once and checks those dependencies against the index.
It compares both spec dictionaries directly with the body's properties and
attributes. Source-header normalization is not an exact saved-spec comparison.
Fragments are assembled into an ephemeral package for existing verification;
there is no merged body transport file or partially loaded emitter input.

Structural and routed verification precede configuration analysis. The saved
configuration pins the selected root, resolved integer defaults/overrides, root
domain, reset policy and graph/definition digests. Current public root admission
has no type-argument override. Native binders derive the loaded values again and
require exact agreement. A legal ordinary extern declaration can be verified in
an anchor while executable refinement still rejects a missing implementation.

Explicit refinement uses the existing independent routed-to-final proof and
hardware verifier. The final root records `ac.anchor_provenance`, containing
exactly `content_identity` and `configuration_identity` as lowercase SHA256
strings. This record is provenance; it does not authenticate source history or
replace refinement or hardware verification.

## Identity and format

Ordinary anchors use `kind="pycircuit-anchor"`, `schema=3` and
`routed_contract=4`. Anchors with a compiler-owned
[selected entry boundary](entry-boundary.md) use `schema=4` and
`routed_contract=5`. The native-resource profile below adds schema 6 / contract 7;
only these three schema/contract pairs are admitted. Superseded experimental
schema 5 / contract 6 requires regeneration;
the retired schema/contract pairs 1/2 and 2/3 and any unsupported or mismatched
versions require regeneration from source units.
Anchors containing compact Queue controls require a toolchain that verifies
that expression form. Use the producing toolchain or a newer compatible one.
The manifest has closed fields for owner, root, configuration and its identity,
complete content identity, file inventory, definition index, retained sources
and producer provenance. Duplicate fields, definitions, source owners, paths and
identities are rejected.

Boundary schema 4 adds exactly `implementation_root` to the configuration object
relative to ordinary schema 3. Its
`{source, definition, variant_id}` row identifies the canonical entry adapter;
the existing manifest root, owner and configuration root identify the logical
Module selected by the user. Both rows must match indexed definitions and source
owners. Closure traversal starts at the implementation root, which reaches the
logical root through its single bound instance. Logical Integer arguments remain
in the existing configuration fields. Reload rederives both identities and
bindings after native admission; it cannot swap roots or substitute actuals.
An unrelated closed caller may be pruned from the saved closure without making
this entry boundary invalid.

Canonical JSON uses literal UTF-8, sorted object keys, compact separators and
only required escapes. It has no floats or nonfinite numbers. Hardware integer
arguments use canonical decimal strings. Payload inventory entries are sorted by
path. Hashes cover canonical bytes without a
newline; the stored manifest has exactly one trailing LF. The manifest itself
is excluded from the payload inventory and its own content identity field is
excluded when computing the complete content hash. Producer version strings
record provenance and do not grant acceptance authority.

Variant identity hashes the source owner, canonical definition and exact spec
and body digests. Owner identity hashes the source package/path. Configuration
identity hashes the closed configuration object; content identity additionally
covers the manifest and its payload digests. These are content identities, not
semantic-equivalence hashes or authentication against a consistent rewrite of
the entire artifact. Locations can affect digests. Source arguments are sorted
by their verified owners before routing; declaration-local routes retain the
[first-discovery ordering contract](routed-anchor.md#routing-and-verification-authority).

Both Python transport and native direct loading enforce these format caps before
payload allocation or MLIR parsing:

| Resource | Maximum |
| --- | ---: |
| Manifest | 4 MiB |
| Payload files | 4,096 |
| Directories | 8,192 |
| Directory depth | 32 |
| Relative path | 1,024 UTF-8 bytes |
| One payload | 16 MiB |
| Aggregate payload | 64 MiB |

Existing graph, proof and clone budgets still apply. The format does not expand
compact Collections or claim lower peak memory without measurement.

## Schema 6: domain/reset/CDC anchors

The new `kind="pycircuit-anchor"`, `schema=6`, `routed_contract=7` pair
stores [the domain/reset/CDC profile](routed-anchor.md#contract-7-domains-reset-policies-and-explicit-cdc).
It retains logical domain attributes, full state policy/operand segments and
canonical CDC native import/instance contracts in exact definition bodies. Its configuration
additionally contains sorted `domain_bindings` records with `instance_path`,
`formal` and `clock_input`. Native validation resolves each actual occurrence
through its complete binding map and compares the reconstructed records exactly.
These refer to logical root arguments, not emitted wire names or physical
synchronizer topology. Reload does not choose a new default domain.

When the selected logical root has `ac.port_domains`, schema 6 additionally
contains `port_domain_bindings`. These canonical sorted records describe each
domain-bearing source port after applying the default: `direction` (`input` or
`output`), `source_ordinal`, `domain` and `clock_input`, with `companion` when the
payload has a physical availability suffix port. Clock ordinals come from the
authenticated implementation root's `ac.domain_clock_inputs`; clock-source
inputs are described by the existing domain bindings. Native reload recomputes
these records from the verified graph and compares the complete configuration.
The Python transport checks only record shape, bounds and canonical ordering.
Anchors without a port map omit this field and retain their existing manifest
shape. Entry normalization preserves the exact map on both logical and
implementation roots.

A registered derived clock adds `clock_sources` to the saved configuration.
The table records external input identities and registered identities in
parent-before-child order. Each registered entry identifies its declaration
owner, the storage occurrence, packed bit offset, parent source and known
initial level. Domain and port rows use `clock_source` for these identities
and `clock_input` for external inputs. Native reload reconstructs the source
graph, domain bindings and startup levels from the anchored bodies and checks
the complete configuration.

Schema 6 permits an ordinary root or the canonical selected entry boundary.
Only the latter adds `implementation_root` to the configuration, with separate
logical and implementation root rows and the same native boundary validation.
Reload preserves the complete contract before entering the shared hardware
refinement chain; it does not upgrade a legacy anchor's policy.

## Publication and relocation

Creation snapshots explicit admitted source units under the existing ordered
publication locks. Native code writes only a fresh private stage; the existing
publisher owns public output replacement, journals and recovery.

Reload distinguishes valid managed controls from a portable artifact-only copy.
Managed inputs use ordered locks and recovery. Present malformed or incomplete
controls fail closed. A portable copy with no controls uses a bounded stable
snapshot without creating input metadata or requiring a writable input parent.
Both paths reject symlinks and input/output overlap. File type, identity and size
are checked around capture and every payload must match its pinned digest.
Native code consumes only the captured tree and independently checks its bounds
and structure.

Additional or missing files and directories reject the artifact. Replacing an
original source provider does not change an existing anchor. Replacing a bundled
body under an unchanged identity rejects it. Invalid input or failed refinement
cannot replace a previously published output; replacing an invalid managed
output follows the existing fail-closed publication policy.
