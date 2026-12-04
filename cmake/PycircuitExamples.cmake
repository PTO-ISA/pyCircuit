# Shared public-command plumbing, extracted from the verified module_loop flow.
enable_testing()
include_guard(GLOBAL)
include(CMakeParseArguments)
option(PYC_EXAMPLE_VERIFY "Register independent example verification" ON)
# Run at directory completion so auxiliary four-state/encoder tests share the
# owning example's tier, including standalone example builds (CMake >= 3.25).
function(pycircuit_label_example_tests)
  get_property(_tests DIRECTORY PROPERTY TESTS)
  if(NOT DEFINED PYC_EXAMPLE_LABELS)
    set(PYC_EXAMPLE_LABELS "examples;nightly")
  endif()
  if(_tests)
    set_tests_properties(${_tests} PROPERTIES LABELS "${PYC_EXAMPLE_LABELS}")
  endif()
endfunction()

function(pycircuit_add_system_verification name cycles timeout)
  set(_cycle_args)
  if(NOT "${cycles}" STREQUAL "")
    if(NOT cycles MATCHES "^[1-9][0-9]*$")
      message(FATAL_ERROR "System verification cycles must be positive when supplied")
    endif()
    list(APPEND _cycle_args --cycles "${cycles}")
  endif()
  add_test(NAME ${name}_system COMMAND "${Python3_EXECUTABLE}"
    "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/verify_example.py"
    --system --ir "${PYC_EXAMPLE_IR}" --source "${CMAKE_CURRENT_SOURCE_DIR}"
    --runner "${PYC_DRIVER}" --toolchain "${PYCIRCUIT_TOOLCHAIN_ROOT}"
    --build "${CMAKE_CURRENT_BINARY_DIR}/system-verification"
    --include "${PYCIRCUIT_RUNTIME_INCLUDE_DIR}"
    ${_cycle_args} --timeout "${timeout}")
  math(EXPR _system_timeout "3 * ${timeout} + 30")
  set_tests_properties(${name}_system PROPERTIES
    LABELS "${PYC_EXAMPLE_LABELS}" TIMEOUT "${_system_timeout}")
endfunction()

function(pycircuit_add_example name)
  cmake_language(DEFER CALL pycircuit_label_example_tests)
  cmake_parse_arguments(EX "" "TOP;PACKAGE;ENTRY_SOURCE;DRIVER;RUNNER;TIMEOUT_SECONDS;CYCLES;SYSTEM_TOP;SYSTEM_ENTRY_SOURCE;SYSTEM_CYCLES;SYSTEM_TIMEOUT_SECONDS" "SOURCES;MODEL_SOURCES;SYSTEM_SOURCES;PROVIDER_UNITS" ${ARGN})
  if(NOT PYC_EXAMPLE_IR)
    set(PYC_EXAMPLE_IR structured)
  endif()
  set(_body_extension ac)
  set(_interface_extension interface.ac)
  set(_source_ir_args --ir acir)
  if(PYC_EXAMPLE_IR STREQUAL "structured")
    if((PYC_EXAMPLE_EXECUTION OR PYC_EXAMPLE_MODEL_TOP) AND
       (NOT PYC_EXAMPLE_EXECUTION MATCHES "^(timing|functional)$" OR NOT PYC_EXAMPLE_MODEL_TOP))
      message(FATAL_ERROR "Structured execution models require a strategy and a model root")
    endif()
    set(_body_extension sac)
    set(_interface_extension interface.sac)
    set(_source_ir_args --ir sac)
  elseif(NOT PYC_EXAMPLE_IR STREQUAL "acir")
    message(FATAL_ERROR "PYC_EXAMPLE_IR must be acir or structured")
  endif()
  foreach(_required TOP PACKAGE ENTRY_SOURCE SOURCES)
    if(NOT EX_${_required})
      message(FATAL_ERROR "pycircuit_add_example requires ${_required}")
    endif()
  endforeach()
  if(EX_UNPARSED_ARGUMENTS)
    message(FATAL_ERROR "Unknown example arguments: ${EX_UNPARSED_ARGUMENTS}")
  endif()
  foreach(_cycles_keyword CYCLES SYSTEM_CYCLES)
    if("${_cycles_keyword}" IN_LIST EX_KEYWORDS_MISSING_VALUES)
      message(FATAL_ERROR "${_cycles_keyword} requires a positive value when supplied")
    endif()
  endforeach()
  if(EX_SYSTEM_TOP OR EX_SYSTEM_ENTRY_SOURCE OR EX_SYSTEM_SOURCES OR EX_SYSTEM_CYCLES)
    foreach(_required SYSTEM_TOP SYSTEM_ENTRY_SOURCE SYSTEM_SOURCES)
      if(NOT EX_${_required})
        message(FATAL_ERROR "System selection requires ${_required}")
      endif()
    endforeach()
    if(DEFINED EX_SYSTEM_CYCLES AND NOT EX_SYSTEM_CYCLES MATCHES "^[1-9][0-9]*$")
      message(FATAL_ERROR "SYSTEM_CYCLES requires a positive integer number of cycles")
    endif()
    # Ordinary aggregate builds retain the reusable module and its independent
    # oracle. Public run selects the separately authored closed system root.
    if(PYC_EXAMPLE_RUN_TARGET)
      set(EX_TOP "${EX_SYSTEM_TOP}")
      set(EX_ENTRY_SOURCE "${EX_SYSTEM_ENTRY_SOURCE}")
      set(EX_SOURCES "${EX_SYSTEM_SOURCES}")
    endif()
  endif()
  if("TIMEOUT_SECONDS" IN_LIST EX_KEYWORDS_MISSING_VALUES)
    message(FATAL_ERROR "TIMEOUT_SECONDS requires a positive integer number of seconds")
  endif()
  if(PYC_EXAMPLE_MODEL_TOP AND EX_MODEL_SOURCES)
    # The declared component closure excludes its consuming System harness.
    # Every definition in each supplied unit is still admitted by native link.
    set(EX_SOURCES "${EX_MODEL_SOURCES}")
  endif()
  if(NOT DEFINED EX_TIMEOUT_SECONDS)
    set(EX_TIMEOUT_SECONDS 180)
  endif()
  if(NOT EX_TIMEOUT_SECONDS MATCHES "^[1-9][0-9]*$")
    message(FATAL_ERROR "TIMEOUT_SECONDS requires a positive integer number of seconds")
  endif()
  if("SYSTEM_TIMEOUT_SECONDS" IN_LIST EX_KEYWORDS_MISSING_VALUES)
    message(FATAL_ERROR "SYSTEM_TIMEOUT_SECONDS requires a positive integer number of seconds")
  endif()
  if(NOT DEFINED EX_SYSTEM_TIMEOUT_SECONDS)
    set(EX_SYSTEM_TIMEOUT_SECONDS "${EX_TIMEOUT_SECONDS}")
  endif()
  if(NOT EX_SYSTEM_TIMEOUT_SECONDS MATCHES "^[1-9][0-9]*$")
    message(FATAL_ERROR "SYSTEM_TIMEOUT_SECONDS requires a positive integer number of seconds")
  endif()
  if(NOT EX_DRIVER)
    set(EX_DRIVER driver.cpp)
  endif()
  if(NOT EX_RUNNER)
    set(EX_RUNNER pycircuit_${name})
  endif()
  string(REPLACE "." "/" _package_path "${EX_PACKAGE}")
  # SOURCES is the explicit dependency order. Each listed file owns modules;
  # dependency manifests still record only the interfaces actually consumed.
  find_package(Python3 REQUIRED COMPONENTS Interpreter)
  if(NOT PYCIRCUIT_DRIVER_EXECUTABLE OR NOT EXISTS "${PYCIRCUIT_DRIVER_EXECUTABLE}")
    message(FATAL_ERROR "Source examples require the installed pycircuit compiler driver")
  endif()
  set(PYC_DRIVER "${PYCIRCUIT_DRIVER_EXECUTABLE}")
  set(_helpers "${PYC_DRIVER}")
  # Reuse the existing publication-safe Ninja directory preparation helper.
  set(_prepare "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/prepare_output.py")
  list(APPEND _helpers "${_prepare}")
  if(DEFINED PYCIRCUIT_PYTHON_DIR)
    file(GLOB_RECURSE _driver_python CONFIGURE_DEPENDS
      "${PYCIRCUIT_PYTHON_DIR}/pycircuit/*.py")
    list(APPEND _helpers ${_driver_python})
  endif()
  file(GLOB _package_configs CONFIGURE_DEPENDS
    "${PYCIRCUIT_TOOLCHAIN_ROOT}/share/pycircuit/cmake/*.cmake")
  list(APPEND _helpers ${_package_configs}
    "${PYCIRCUIT_TOOLCHAIN_ROOT}/share/pycircuit/toolchain-metadata.json")
  foreach(_name pycircuit-source-unit pycircuit-link pycircuit-emit)
    set(_helper "${PYCIRCUIT_TOOLCHAIN_ROOT}/bin/${_name}${CMAKE_EXECUTABLE_SUFFIX}")
    if(NOT EXISTS "${_helper}")
      message(FATAL_ERROR "Installed compiler helper is missing: ${_helper}")
    endif()
    list(APPEND _helpers "${_helper}")
  endforeach()
  set(_units "${CMAKE_CURRENT_BINARY_DIR}/units")
  set(_unit_dirs)
  set(_interfaces)
  set(_link_inputs)
  set(_source_stems)
  set(_provider_source_records)
  set(_examples_root "${CMAKE_CURRENT_SOURCE_DIR}/..")
  file(REAL_PATH "${_examples_root}" _examples_root)
  set(_provider_index 0)
  foreach(_provider IN LISTS EX_PROVIDER_UNITS)
    string(REPLACE "|" ";" _provider_fields "${_provider}")
    list(LENGTH _provider_fields _provider_field_count)
    if(NOT _provider_field_count EQUAL 3)
      message(FATAL_ERROR
        "PROVIDER_UNITS entries must be root|package|source: ${_provider}")
    endif()
    list(GET _provider_fields 0 _provider_root)
    list(GET _provider_fields 1 _provider_package)
    list(GET _provider_fields 2 _provider_file)
    if(IS_ABSOLUTE "${_provider_root}" OR
       IS_ABSOLUTE "${_provider_file}" OR
       _provider_file MATCHES "(^|/)\\.\\.(/|$)" OR
       NOT _provider_file MATCHES "^[A-Za-z0-9_./-]+\\.py$" OR
       NOT _provider_package MATCHES "^[A-Za-z_][A-Za-z0-9_]*(\\.[A-Za-z_][A-Za-z0-9_]*)*$")
      message(FATAL_ERROR "PROVIDER_UNITS contains an unsafe root/package/source: ${_provider}")
    endif()
    get_filename_component(_provider_root "${_provider_root}" ABSOLUTE
      BASE_DIR "${CMAKE_CURRENT_SOURCE_DIR}")
    file(REAL_PATH "${_provider_root}" _provider_root)
    cmake_path(IS_PREFIX _examples_root "${_provider_root}" NORMALIZE _provider_root_in_examples)
    if(NOT _provider_root_in_examples OR
       NOT EXISTS "${_provider_root}/${_provider_file}")
      message(FATAL_ERROR "PROVIDER_UNITS source must exist under examples/: ${_provider}")
    endif()
    get_filename_component(_provider_stem "${_provider_file}" NAME_WE)
    string(REPLACE "." "_" _provider_package_key "${_provider_package}")
    set(_provider_unit "${_units}/provider_${_provider_index}_${_provider_package_key}_${_provider_stem}")
    set(_provider_imports)
    set(_provider_depends "${_provider_root}/${_provider_file}" ${_helpers} ${_interfaces})
    foreach(_prior IN LISTS _unit_dirs)
      list(APPEND _provider_imports -I "${_prior}")
    endforeach()
    add_custom_command(
      OUTPUT "${_provider_unit}/${_provider_stem}.${_body_extension}"
        "${_provider_unit}/${_provider_stem}.${_interface_extension}"
        "${_provider_unit}/unit.json"
      BYPRODUCTS "${_provider_unit}/${_provider_stem}.d"
      COMMAND "${CMAKE_COMMAND}" -E make_directory "${_units}"
      COMMAND "${Python3_EXECUTABLE}" "${_prepare}" "${_provider_unit}"
      COMMAND "${PYC_DRIVER}" compile -c "${_provider_root}/${_provider_file}"
        --source-root "${_provider_root}" --package-prefix "${_provider_package}"
        ${_provider_imports} ${_source_ir_args} -o "${_provider_unit}" --replace
      DEPFILE "${_provider_unit}/${_provider_stem}.d"
      DEPENDS ${_provider_depends} VERBATIM)
    list(APPEND _unit_dirs "${_provider_unit}")
    list(APPEND _interfaces "${_provider_unit}/${_provider_stem}.${_interface_extension}"
      "${_provider_unit}/unit.json")
    list(APPEND _link_inputs "${_provider_unit}/${_provider_stem}.${_body_extension}"
      "${_provider_unit}/${_provider_stem}.${_interface_extension}"
      "${_provider_unit}/unit.json")
    list(APPEND _provider_source_records
      "${_provider_package}|${_provider_stem}")
    math(EXPR _provider_index "${_provider_index} + 1")
  endforeach()
  foreach(_file IN LISTS EX_SOURCES)
    if(IS_ABSOLUTE "${_file}" OR _file MATCHES "(^|/)\\.\\.(/|$)" OR NOT _file MATCHES "\\.py$")
      message(FATAL_ERROR "Example source must be a relative Python path: ${_file}")
    endif()
    string(REGEX REPLACE "\\.py$" "" _stem "${_file}")
    list(APPEND _source_stems "${_stem}")
  endforeach()
  foreach(_file IN LISTS EX_SOURCES)
    get_filename_component(_source "${_file}" NAME_WE)
    string(REGEX REPLACE "\\.py$" "" _stem "${_file}")
    set(_imports)
    set(_dependencies "${CMAKE_CURRENT_SOURCE_DIR}/${_file}" ${_helpers})
    foreach(_prior IN LISTS _unit_dirs)
      list(APPEND _imports -I "${_prior}")
    endforeach()
    list(APPEND _dependencies ${_interfaces})
    add_custom_command(OUTPUT "${_units}/${_stem}/${_source}.${_body_extension}" "${_units}/${_stem}/${_source}.${_interface_extension}" "${_units}/${_stem}/unit.json"
      BYPRODUCTS "${_units}/${_stem}/${_source}.d"
      COMMAND "${CMAKE_COMMAND}" -E make_directory "${_units}"
      COMMAND "${Python3_EXECUTABLE}" "${_prepare}" "${_units}/${_stem}"
      COMMAND "${PYC_DRIVER}" compile -c "${CMAKE_CURRENT_SOURCE_DIR}/${_file}" --source-root "${CMAKE_CURRENT_SOURCE_DIR}" --package-prefix "${EX_PACKAGE}" ${_imports} ${_source_ir_args} -o "${_units}/${_stem}" --replace
      DEPFILE "${_units}/${_stem}/${_source}.d" DEPENDS ${_dependencies} VERBATIM)
    list(APPEND _unit_dirs "${_units}/${_stem}")
    list(APPEND _interfaces "${_units}/${_stem}/${_source}.${_interface_extension}" "${_units}/${_stem}/unit.json")
    list(APPEND _link_inputs "${_units}/${_stem}/${_source}.${_body_extension}" "${_units}/${_stem}/${_source}.${_interface_extension}" "${_units}/${_stem}/unit.json")
  endforeach()
  set(_final "${CMAKE_CURRENT_BINARY_DIR}/${EX_ENTRY_SOURCE}.ac")
  set(_execution_args)
  if(PYC_EXAMPLE_EXECUTION)
    if(NOT PYC_EXAMPLE_EXECUTION MATCHES "^(functional|timing)$")
      message(FATAL_ERROR "Execution strategy must be functional or timing")
    endif()
    list(APPEND _execution_args --execution "${PYC_EXAMPLE_EXECUTION}")
  endif()
  if(PYC_EXAMPLE_MODEL_TOP)
    set(EX_TOP "${PYC_EXAMPLE_MODEL_TOP}")
  endif()
  if(PYC_EXAMPLE_IR STREQUAL "structured")
    set(_structured "${CMAKE_CURRENT_BINARY_DIR}/structured")
    set(_structured_ir "${_structured}/design.gfir.mlir")
    set(_opt "${PYCIRCUIT_TOOLCHAIN_ROOT}/bin/pycircuit-opt${CMAKE_EXECUTABLE_SUFFIX}")
    if(NOT EXISTS "${_opt}")
      message(FATAL_ERROR "Installed compiler helper is missing: ${_opt}")
    endif()
    add_custom_command(OUTPUT "${_structured}/gfir.json"
      BYPRODUCTS "${_structured_ir}"
      COMMAND "${Python3_EXECUTABLE}" "${_prepare}" "${_structured}"
      COMMAND "${PYC_DRIVER}" link ${_unit_dirs} --top "${EX_TOP}" --ir structured
        --target gfir ${_execution_args} -o "${_structured}" --replace
      DEPENDS ${_link_inputs} ${_helpers} VERBATIM)
    add_custom_command(OUTPUT "${_final}"
      COMMAND "${PYC_DRIVER}" link --from-gfir "${_structured}" --target final
        -o "${_final}" --replace
      DEPENDS "${_structured}/gfir.json" "${_structured_ir}" "${_opt}"
        ${_helpers} VERBATIM)
  else()
    add_custom_command(OUTPUT "${_final}"
      COMMAND "${PYC_DRIVER}" link ${_unit_dirs} --top "${EX_TOP}" --ir acir
        ${_execution_args} -o "${_final}" --replace
      DEPENDS ${_link_inputs} ${_helpers} VERBATIM)
  endif()
  if(PYC_EXAMPLE_RTL_MODE AND NOT PYC_EXAMPLE_RTL_MODE MATCHES "^(managed|physical)$")
    message(FATAL_ERROR "PYC_EXAMPLE_RTL_MODE must be managed or physical")
  endif()
  set(_authored_driver TRUE)
  if(NOT EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/${EX_DRIVER}" AND NOT IS_ABSOLUTE "${EX_DRIVER}")
    set(_authored_driver FALSE)
  endif()
  foreach(_target cpp verilog)
    set(_rtl_mode_args)
    if(_target STREQUAL "verilog" AND PYC_EXAMPLE_RTL_MODE)
      list(APPEND _rtl_mode_args --rtl-mode "${PYC_EXAMPLE_RTL_MODE}")
    endif()
    set(_byproducts "${CMAKE_CURRENT_BINARY_DIR}/${_target}/CMakeLists.txt"
      "${CMAKE_CURRENT_BINARY_DIR}/${_target}/ports.json")
    foreach(_stem IN LISTS _source_stems)
      list(APPEND _byproducts
        "${CMAKE_CURRENT_BINARY_DIR}/${_target}/sources/${_package_path}/${_stem}.source-map.json")
    endforeach()
    if(_target STREQUAL "cpp")
      list(APPEND _byproducts "${CMAKE_CURRENT_BINARY_DIR}/cpp/pycircuit_system.hpp"
        "${CMAKE_CURRENT_BINARY_DIR}/cpp/pycircuit_support.hpp")
      foreach(_stem IN LISTS _source_stems)
        list(APPEND _byproducts "${CMAKE_CURRENT_BINARY_DIR}/cpp/sources/${_package_path}/${_stem}.hpp"
          "${CMAKE_CURRENT_BINARY_DIR}/cpp/sources/${_package_path}/${_stem}.cpp")
      endforeach()
    else()
      list(APPEND _byproducts "${CMAKE_CURRENT_BINARY_DIR}/verilog/design_top.sv")
      foreach(_stem IN LISTS _source_stems)
        list(APPEND _byproducts
          "${CMAKE_CURRENT_BINARY_DIR}/verilog/sources/${_package_path}/${_stem}.v")
      endforeach()
    endif()
    foreach(_provider_record IN LISTS _provider_source_records)
      string(REPLACE "|" ";" _provider_parts "${_provider_record}")
      list(GET _provider_parts 0 _provider_package)
      list(GET _provider_parts 1 _provider_stem)
      string(REPLACE "." "/" _provider_path "${_provider_package}")
      list(APPEND _byproducts
        "${CMAKE_CURRENT_BINARY_DIR}/${_target}/sources/${_provider_path}/${_provider_stem}.source-map.json")
      if(_target STREQUAL "cpp")
        list(APPEND _byproducts
          "${CMAKE_CURRENT_BINARY_DIR}/cpp/sources/${_provider_path}/${_provider_stem}.hpp"
          "${CMAKE_CURRENT_BINARY_DIR}/cpp/sources/${_provider_path}/${_provider_stem}.cpp")
      else()
        list(APPEND _byproducts
          "${CMAKE_CURRENT_BINARY_DIR}/verilog/sources/${_provider_path}/${_provider_stem}.v")
      endif()
    endforeach()
    if(PYC_EXAMPLE_MODEL_TOP OR NOT _authored_driver)
      # A source-only helper/record unit has no .cpp/.v translation unit.
      # Selected model consumers build the actual receipt-owned source list in
      # a separate generated CMake project. Declare only invariant outer glue;
      # run validates the complete publication before that consumer is built.
      set(_byproducts "${CMAKE_CURRENT_BINARY_DIR}/${_target}/CMakeLists.txt"
        "${CMAKE_CURRENT_BINARY_DIR}/${_target}/ports.json")
      if(_target STREQUAL "cpp")
        list(APPEND _byproducts "${CMAKE_CURRENT_BINARY_DIR}/cpp/pycircuit_system.hpp"
          "${CMAKE_CURRENT_BINARY_DIR}/cpp/pycircuit_support.hpp")
      else()
        list(APPEND _byproducts "${CMAKE_CURRENT_BINARY_DIR}/verilog/design_top.sv")
      endif()
    endif()
    add_custom_command(OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/${_target}/generated.json"
      BYPRODUCTS ${_byproducts}
      COMMAND "${Python3_EXECUTABLE}" "${_prepare}" "${CMAKE_CURRENT_BINARY_DIR}/${_target}"
      COMMAND "${PYC_DRIVER}" emit "${_final}" --target ${_target} ${_rtl_mode_args} -o "${CMAKE_CURRENT_BINARY_DIR}/${_target}" --replace
      DEPENDS "${_final}" ${_helpers} VERBATIM)
    add_custom_target(${name}_${_target}_artifacts ALL DEPENDS "${CMAKE_CURRENT_BINARY_DIR}/${_target}/generated.json")
  endforeach()
  if(PYC_EXAMPLE_RUN_TARGET)
    if(NOT PYC_EXAMPLE_RUN_TARGET MATCHES "^(cpp|verilog)$")
      message(FATAL_ERROR "Simulation target must be cpp or verilog")
    endif()
    if(TARGET pycircuit_simulation_artifacts)
      message(FATAL_ERROR "Run one example directory, not the aggregate example catalog")
    endif()
    add_custom_target(pycircuit_simulation_artifacts DEPENDS ${name}_${PYC_EXAMPLE_RUN_TARGET}_artifacts)
  endif()
  # A selected execution-model entry has a typed input protocol, not a second
  # author-written System. The installed public run adapter consumes it.
  if(PYC_EXAMPLE_MODEL_TOP)
    return()
  endif()
  if(NOT _authored_driver)
    # The linked System may inline source units or omit helper-only units.
    # Let the generated project declare the actual translation units, just
    # as the public `pycircuit run` entry point does.
    set(_runner_build "${CMAKE_CURRENT_BINARY_DIR}/generated-runner")
    add_custom_target(${EX_RUNNER} ALL
      COMMAND "${CMAKE_COMMAND}" -S "${CMAKE_CURRENT_BINARY_DIR}/cpp"
        -B "${_runner_build}" -G Ninja
        "-DCMAKE_BUILD_TYPE=Release" "-Dpycircuit_DIR=${pycircuit_DIR}"
        "-DCMAKE_CXX_COMPILER=${CMAKE_CXX_COMPILER}"
      COMMAND "${CMAKE_COMMAND}" --build "${_runner_build}" --target pycircuit_sim
      COMMAND "${CMAKE_COMMAND}" -E copy_if_different
        "${_runner_build}/bin/pycircuit_sim${CMAKE_EXECUTABLE_SUFFIX}"
        "${CMAKE_CURRENT_BINARY_DIR}/${EX_RUNNER}${CMAKE_EXECUTABLE_SUFFIX}"
      DEPENDS ${name}_cpp_artifacts VERBATIM)
    if(PYC_EXAMPLE_VERIFY)
      pycircuit_add_system_verification(${name} "${EX_CYCLES}" "${EX_SYSTEM_TIMEOUT_SECONDS}")
    endif()
    return()
  endif()
  set(_sources)
  foreach(_stem IN LISTS _source_stems)
    list(APPEND _sources "${CMAKE_CURRENT_BINARY_DIR}/cpp/sources/${_package_path}/${_stem}.cpp")
  endforeach()
  foreach(_provider_record IN LISTS _provider_source_records)
    string(REPLACE "|" ";" _provider_parts "${_provider_record}")
    list(GET _provider_parts 0 _provider_package)
    list(GET _provider_parts 1 _provider_stem)
    string(REPLACE "." "/" _provider_path "${_provider_package}")
    list(APPEND _sources
      "${CMAKE_CURRENT_BINARY_DIR}/cpp/sources/${_provider_path}/${_provider_stem}.cpp")
  endforeach()
  set_source_files_properties(${_sources} PROPERTIES GENERATED TRUE)
  add_executable(${EX_RUNNER} "${EX_DRIVER}" ${_sources})
  add_dependencies(${EX_RUNNER} ${name}_cpp_artifacts)
  target_compile_features(${EX_RUNNER} PRIVATE cxx_std_20)
  target_include_directories(${EX_RUNNER} PRIVATE "${CMAKE_CURRENT_BINARY_DIR}/cpp")
  target_link_libraries(${EX_RUNNER} PRIVATE pycircuit::pyc6_runtime)
  if(NOT PYC_EXAMPLE_VERIFY)
    return()
  endif()
  find_program(VERILATOR_EXECUTABLE verilator REQUIRED)
  add_test(NAME ${name} COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/verify_example.py"
    --ir "${PYC_EXAMPLE_IR}" --source "${CMAKE_CURRENT_SOURCE_DIR}"
    --runner "$<TARGET_FILE:${EX_RUNNER}>" --build "${CMAKE_CURRENT_BINARY_DIR}"
    --include "${PYCIRCUIT_RUNTIME_INCLUDE_DIR}" --verilator "${VERILATOR_EXECUTABLE}"
    --timeout "${EX_TIMEOUT_SECONDS}")
  if(NOT DEFINED PYC_EXAMPLE_LABELS)
    set(PYC_EXAMPLE_LABELS "examples;nightly")
  endif()
  math(EXPR _test_timeout "4 * ${EX_TIMEOUT_SECONDS} + 30")
  set_tests_properties(${name} PROPERTIES
    LABELS "${PYC_EXAMPLE_LABELS}" TIMEOUT "${_test_timeout}")
  if(EX_SYSTEM_TOP)
    pycircuit_add_system_verification(${name} "${EX_SYSTEM_CYCLES}" "${EX_SYSTEM_TIMEOUT_SECONDS}")
  endif()
endfunction()
