#!/usr/bin/env bash
set -euo pipefail
source "$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)/lib.sh"
tier=gate
list_only=0
while (($#)); do
  case "$1" in
    --tier) tier="${2:?--tier requires gate or nightly}"; shift 2 ;;
    --list) list_only=1; shift ;;
    -h|--help) echo "Usage: $0 [--tier gate|nightly] [--list]"; exit 0 ;;
    *) pyc_die "unknown option: $1" ;;
  esac
done
[[ "$tier" == gate || "$tier" == nightly ]] || pyc_die "tier must be gate or nightly"
if ((!list_only)); then
  pyc_begin_test_run api "$tier"
fi
export PYTHONDONTWRITEBYTECODE=1
export PYTHONPATH="$(pyc_pythonpath)"
pyc_set_public_helpers
cd "${PYC_ROOT_DIR}"
# Reconfigure the existing native build; never create a second test toolchain.
[[ -f "${PYC_BUILD_DIR}/CMakeCache.txt" ]] || pyc_die "build the CompilerDev testing profile first"
gate_python_tests=(
  tests/system/test_structured_historical_oracles.py::test_historical_serial_methods
  tests/system/test_structured_historical_oracles.py::test_historical_source_interface
)
nightly_python_tests=(
  tests/system/test_functional_float_source.py
  tests/system/test_functional_numeric_source.py
  tests/system/test_runtime_install.py
  tests/system/test_resource_runtime.py
  tests/system/test_public_emit.py
  tests/system/test_driver_compile_link.py
  tests/system/test_source_compile_publication.py
  tests/system/test_source_assertion_controls.py
  tests/system/test_acir_authored_checks.py
  tests/system/test_acir_provider_authority.py
  tests/system/test_source_numeric_expressions.py
  tests/system/test_source_numeric_next.py
  tests/system/test_masked_next_register.py
  tests/system/test_scalar_generic_modules.py
  tests/system/test_generic_assignment_roundtrip.py
  tests/system/test_generic_multi_assignment.py
  tests/system/test_stateful_static_parameters.py
  tests/system/test_physical_rtl_export.py
  tests/system/test_physical_projection_rejections.py
  tests/system/test_final_hwir_stage.py
  tests/system/test_final_state_endpoints.py
  tests/system/test_source_system_execution.py
  tests/system/test_bound_method_control.py
  tests/system/test_structured_transaction_surface.py
  tests/system/test_structured_historical_graph.py
  tests/system/test_structured_historical_oracles.py
  tests/system/test_shared_execution_models.py
  tests/system/test_clocked_fixedpoint.py
  tests/system/test_structured_dff_storage.py
  tests/system/test_storage_selection.py
  tests/system/test_installed_model_project.py
  tests/system/test_boolean_record_fields.py
  tests/system/test_source_literal_constants.py
  tests/system/test_sibling_calls_and_order.py
  tests/system/test_auto_rule_dataflow.py
  tests/system/test_four_state_frontend_system.py
  tests/system/test_four_state_runtime_unknown.py
  tests/system/test_module_statement_parity.py
  tests/system/test_dynamic_bits_index.py
  tests/system/test_memory_rule_calls.py
  tests/system/test_raw_memory_source.py
  tests/system/test_rule_formal_proposals.py
  tests/system/test_rule_formal_demands.py
  tests/system/test_rule_writes_budget.py
  tests/system/test_explicit_leaf_type_contract.py
  tests/system/test_compact_loop_publication.py
  tests/system/test_rule_scf_control.py
  tests/system/test_saved_anchor.py
  tests/system/test_anchor_state_reset.py
  tests/system/test_saved_anchor_variants.py
  tests/system/test_selected_module_proposals.py
  tests/system/test_source_rule_queues.py
  tests/system/test_queue_configuration.py
  tests/system/test_routed_queue_controls.py
  tests/system/test_structured_forward_wiring.py
  tests/system/test_structured_raw_queue_admission.py
  tests/system/test_rule_resource_demand.py
  tests/system/test_rule_queue_external_pop.py
  tests/system/test_hierarchical_state_rules.py
  tests/system/test_queue_rule_pipeline_example.py
  tests/system/test_module_scalar_outputs.py
  tests/system/test_void_module_results.py
  tests/system/test_source_captured_validity.py
  tests/system/test_unannotated_rule_execution.py
  tests/system/test_source_map.py
  tests/system/test_source_preview_workflow.py
  tests/system/test_source_unit_packet.py
  tests/system/test_source_module_units.py
  tests/system/test_source_design_bridge.py
  tests/system/test_source_namespace_bindings.py
  tests/system/test_lexical_module_units.py
  tests/system/test_control_flow_source_fixtures.py
  tests/system/test_cross_scope_partial.py
  tests/system/test_source_transport_mlir.py
  tests/system/test_cpp_source_parts.py
  tests/system/test_model_abi.py
  tests/system/test_source_rtl.py
  tests/system/test_enum_source_units.py
  tests/system/test_final_record_declarations.py
  tests/system/test_final_value_declarations.py
  tests/system/test_source_unit_pair_verification.py
  tests/system/test_source_interface_public.py
  tests/system/test_source_unit_cmake_build.py
  tests/system/test_example_build.py
  tests/system/test_register_pipeline_example.py
  tests/system/test_incremental_build.py
  tests/system/test_relocated_compiler.py
  tests/system/test_publication_process_recovery.py
  tests/system/test_cmake_presets.py
)
cmake -S "${PYC_ROOT_DIR}" -B "${PYC_BUILD_DIR}" -DPYC_BUILD_TESTING=ON -DPYC_TEST_TIER="${tier}"
if ((list_only)); then
  pyc_list_tests api "$tier" "${PYC_BUILD_DIR}"
  if [[ "$tier" == nightly ]]; then
    printf "Nightly Python tests: %s\n" "${nightly_python_tests[*]}" >&2
  else
    printf "Gate Python tests: %s\n" "${gate_python_tests[*]}" >&2
  fi
  exit 0
fi
pyc_list_tests api "$tier" "${PYC_BUILD_DIR}" \
  > "${docs_gate_dir}/api-${tier}-selection.json"
rm -f "${PYC_BUILD_DIR}/api-${tier}.xml" "${docs_gate_dir}/api-${tier}.xml"
# Preserve CTest's detailed result even if a test fails.
status=0
cmake --build "${PYC_BUILD_DIR}" --target check-pycircuit --parallel "${PYC_TEST_JOBS:-4}" || status=$?
if [[ -f "${PYC_BUILD_DIR}/api-${tier}.xml" ]]; then
  cp "${PYC_BUILD_DIR}/api-${tier}.xml" "${docs_gate_dir}/api-${tier}.xml"
fi
((status == 0)) || exit "$status"
if [[ "$tier" == nightly ]]; then
  "${PYC_PYTHON_EXECUTABLE:-python3}" -m pytest -q "${nightly_python_tests[@]}" \
    --junitxml="${docs_gate_dir}/api-package-nightly.xml"
else
  "${PYC_PYTHON_EXECUTABLE:-python3}" -m pytest -q "${gate_python_tests[@]}" \
    --junitxml="${docs_gate_dir}/api-package-gate.xml"
fi
pyc_finish_test_run api "$tier" "common-ir-source-runtime"
