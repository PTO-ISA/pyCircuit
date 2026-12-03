# Source preview fixture

`design_top.py` defines a closed System that instances the reusable Counter
module twice. The three Python files publish separate Structured Source Units,
including the declaration-only `types.py` owner. CMake saves and verifies a
Structured GFIR package, reloads it to publish final HWIR, then emits C++ and
Verilog from the same final snapshot. Each runner uses the installed Runtime
package.

`hold_top.py`, `zero_rule_top.py`, and `failure_top.py` exercise registered
hold, an empty System on a finite clock schedule, and a source assertion
failure following a successful state update. The independent `oracle.py`
checks the observation values, epoch sequence, and JSONL completion.

## Reproduce the workflow

Configure and build this checked-in CMake project with
`PYCIRCUIT_RUNTIME_PREFIX` pointing to a pyCircuit installation. Run the
generated executables in `model-cpp/bin` and `model-verilog/bin` with
`--cycles 3` and `+cycles=3`, respectively. Save the JSONL events from each
runner and pass both filenames to `oracle.py`.
