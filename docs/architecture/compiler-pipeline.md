# Compiler pipeline

The active compiler processes source one unit at a time, links an explicit
closure, verifies a common final design, then selects a backend:

1. `pycircuit compile -c source.py` captures exactly one Python source and
   publishes its body, interface, dependency file, and unit receipt.
2. Parent sources import compiler-published interfaces through explicit `-I`
   unit directories. The compiler does not fall back to child Python bodies.
3. `pycircuit link <units...> --top ...` validates the complete unit closure,
   resolves instances, and publishes one verified final design.
4. `pycircuit emit <design_top.ac> --target cpp|verilog` verifies the final
   input and emits the chosen target.

The same saved final design is input to both backends. No whole-system capture
followed by source splitting is allowed. C++ output keeps one implementation
source group per source unit, plus generated core/runtime glue. Generated CMake
compiles those units separately as `pycircuit_modules`; the host driver links
them with the shared Runtime.

Runtime-only CMake exports `pycircuit::pyc6_runtime` without LLVM discovery.
CompilerDev includes native compiler development targets and requires exact
LLVM/MLIR 22.1.8.

## IR stages and library boundaries

The compiler uses three IR stages.

| Layer | Artifact stage | Information and consumers |
| --- | --- | --- |
| ACIR | Source unit | A typed body, interface and receipt for one source. The body preserves module definitions, instances, Rules, Methods, state effects and ordered control. |
| GFIR | Linked package | A selected root and resolved definitions. Shared Methods, state and resource semantics remain structured until hardware refinement. An explicit `--target gfir` publishes `gfir.json` and `design.gfir.mlir` for independent verification and reload. |
| HWIR | Final hardware | Physical storage instances and verified pins after logical-state refinement; the common input to the current C++ and Verilog backends. |

Layer names do not require distinct spellings for every operation. Shared
values and types retain `ac.*` and `!ac.*`. The ACIR dialect identifies
source-only operations with the `ac.source.*` prefix. Source `ac.source.state`
declarations become `gfir.var` in GFIR. HWIR names the
final stage using the existing hardware operations; it does not introduce a
complete `hwir.*` dialect.

`ACIRCore` owns shared types, attributes and grammar. `ACIRDialect` defines
source and shared hardware operations, and `GFIRDialect` defines linked operations.
`ACIRSourceCompiler` constructs and checks source ACIR and resolves
its explicit closure through `linkStructuredUnits`. `GFIRStructured` verifies
the linked program, including type, actual-instance, candidate and control
relationships. `GFIRToHWIR` provides `pycircuit-opt --gfir-to-hwir` and uses that
verified program to build hardware. `HWIRValidation` provides
`verifyHardwarePackage` and `pycircuit-opt --ac-verify-hardware`.

The [source-unit workflow](../development/source-unit-workflow.md) shows
publication and saved GFIR reload. For older artifacts, see the
[format migration notes](saved-anchor.md#legacy-artifact-migration).
Unsupported source or backend capabilities fail before output publication; see
[known limitations](../development/known-limitations.md).
