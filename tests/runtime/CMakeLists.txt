add_executable(sched-flow-runtime-test contract.cpp)
target_link_libraries(sched-flow-runtime-test PRIVATE sched_flow::runtime)
target_include_directories(sched-flow-runtime-test PRIVATE
  "${PROJECT_SOURCE_DIR}/src/runtime")
set_target_properties(sched-flow-runtime-test PROPERTIES
  CXX_EXTENSIONS OFF CXX_SCAN_FOR_MODULES OFF COMPILE_WARNING_AS_ERROR ON)
target_compile_options(sched-flow-runtime-test PRIVATE
  -Wall -Wextra -Wpedantic -fno-exceptions)
add_test(NAME sched-flow.runtime COMMAND sched-flow-runtime-test)
set_tests_properties(sched-flow.runtime PROPERTIES LABELS integration TIMEOUT 20)

add_executable(sched-flow-runtime-smt-test smt.cpp)
target_link_libraries(sched-flow-runtime-smt-test
  PRIVATE sched_flow::runtime sched-flow-operation-control
          PkgConfig::SchedFlowLiburing)
target_include_directories(sched-flow-runtime-smt-test PRIVATE
  "${PROJECT_SOURCE_DIR}/src/runtime"
  "${PROJECT_SOURCE_DIR}/src/cpu/admission"
  "${PROJECT_SOURCE_DIR}/src/cpu/workers"
  "${PROJECT_SOURCE_DIR}/src/cpu/kernels"
  "${PROJECT_SOURCE_DIR}/src/io/uring"
  "${PROJECT_SOURCE_DIR}/src/io/files")
set_target_properties(sched-flow-runtime-smt-test PROPERTIES
  CXX_EXTENSIONS OFF CXX_SCAN_FOR_MODULES OFF COMPILE_WARNING_AS_ERROR ON)
target_compile_options(sched-flow-runtime-smt-test PRIVATE
  -Wall -Wextra -Wpedantic -fno-exceptions)
target_link_options(sched-flow-runtime-smt-test PRIVATE
  LINKER:--wrap=pthread_create LINKER:--wrap=pthread_join)
add_test(NAME sched-flow.runtime-development-smt COMMAND sched-flow-runtime-smt-test)
add_test(NAME sched-flow.runtime-topology COMMAND sched-flow-runtime-smt-test production)
add_test(NAME sched-flow.runtime-distinct-cores COMMAND sched-flow-runtime-smt-test distinct)
add_test(NAME sched-flow.runtime-owner-results COMMAND sched-flow-runtime-smt-test owner-results)
set_tests_properties(sched-flow.runtime-development-smt sched-flow.runtime-topology
  sched-flow.runtime-distinct-cores sched-flow.runtime-owner-results PROPERTIES
  LABELS integration TIMEOUT 20 SKIP_RETURN_CODE 77)

# The SMT development replay uses source-private runtime placement controls.
add_executable(sched-flow-smt-replay
  "${PROJECT_SOURCE_DIR}/benchmarks/cpu-workloads/smt.cpp")
target_link_libraries(sched-flow-smt-replay
  PRIVATE sched_flow::runtime sched-flow-operation-control
          PkgConfig::SchedFlowLiburing)
target_include_directories(sched-flow-smt-replay PRIVATE
  "${PROJECT_SOURCE_DIR}/src/runtime"
  "${PROJECT_SOURCE_DIR}/src/cpu/admission"
  "${PROJECT_SOURCE_DIR}/src/cpu/workers"
  "${PROJECT_SOURCE_DIR}/src/cpu/kernels"
  "${PROJECT_SOURCE_DIR}/src/io/uring"
  "${PROJECT_SOURCE_DIR}/src/io/files")
set_target_properties(sched-flow-smt-replay PROPERTIES
  CXX_EXTENSIONS OFF CXX_SCAN_FOR_MODULES OFF COMPILE_WARNING_AS_ERROR ON)
target_compile_options(sched-flow-smt-replay PRIVATE -Wall -Wextra -Wpedantic)

add_executable(sched-flow-prefetch-test adaptive_prefetch.cpp)
target_link_libraries(sched-flow-prefetch-test PRIVATE sched_flow::runtime)
target_include_directories(sched-flow-prefetch-test PRIVATE
  "${PROJECT_SOURCE_DIR}/src/runtime")
set_target_properties(sched-flow-prefetch-test PROPERTIES
  CXX_EXTENSIONS OFF CXX_SCAN_FOR_MODULES OFF COMPILE_WARNING_AS_ERROR ON)
target_compile_options(sched-flow-prefetch-test PRIVATE
  -Wall -Wextra -Wpedantic -fno-exceptions)
foreach(scenario IN ITEMS backlog service inconclusive guard-regression
                          boundaries deadline-rates)
  add_test(NAME "sched-flow.prefetch-${scenario}"
    COMMAND sched-flow-prefetch-test "${scenario}")
  set_tests_properties("sched-flow.prefetch-${scenario}" PROPERTIES
    LABELS unit TIMEOUT 20)
endforeach()

add_subdirectory(consumer)
add_subdirectory(consumer/provider)

get_property(consumer_multi_config GLOBAL PROPERTY GENERATOR_IS_MULTI_CONFIG)
add_test(NAME sched-flow.runtime-installed-consumer
  COMMAND "${CMAKE_COMMAND}"
    "-Dproducer_build=${PROJECT_BINARY_DIR}"
    "-Dproducer_libdir=${CMAKE_INSTALL_LIBDIR}"
    "-Dconsumer_source=${CMAKE_CURRENT_SOURCE_DIR}/consumer"
    "-Dtest_root=${CMAKE_CURRENT_BINARY_DIR}"
    "-Dgenerator=${CMAKE_GENERATOR}"
    "-Dgenerator_platform=${CMAKE_GENERATOR_PLATFORM}"
    "-Dgenerator_toolset=${CMAKE_GENERATOR_TOOLSET}"
    "-Dmulti_config=${consumer_multi_config}"
    "-Dcompiler=${CMAKE_CXX_COMPILER}"
    "-Dconfig=$<CONFIG>"
    "-Dctest=${CMAKE_CTEST_COMMAND}"
    -P "${CMAKE_CURRENT_SOURCE_DIR}/../installed-consumer.cmake"
)
set_tests_properties(sched-flow.runtime-installed-consumer
  PROPERTIES LABELS consumer TIMEOUT 120)

add_test(NAME sched-flow.runtime-provider-installed
  COMMAND "${CMAKE_COMMAND}"
    "-Dproducer_build=${PROJECT_BINARY_DIR}"
    "-Dproducer_libdir=${CMAKE_INSTALL_LIBDIR}"
    "-Dconsumer_source=${CMAKE_CURRENT_SOURCE_DIR}/consumer/provider"
    "-Dtest_root=${CMAKE_CURRENT_BINARY_DIR}"
    "-Dgenerator=${CMAKE_GENERATOR}"
    "-Dgenerator_platform=${CMAKE_GENERATOR_PLATFORM}"
    "-Dgenerator_toolset=${CMAKE_GENERATOR_TOOLSET}"
    "-Dmulti_config=${consumer_multi_config}"
    "-Dcompiler=${CMAKE_CXX_COMPILER}"
    "-Dconfig=$<CONFIG>"
    "-Dctest=${CMAKE_CTEST_COMMAND}"
    -Dconsumer_parallel=1
    -P "${CMAKE_CURRENT_SOURCE_DIR}/../installed-consumer.cmake")
set_tests_properties(sched-flow.runtime-provider-installed
  PROPERTIES LABELS "consumer;provider" TIMEOUT 120)

option(SCHED_FLOW_BUILD_SATURATED_SMT "Build the development-only saturated SMT runner" OFF)
if(SCHED_FLOW_BUILD_SATURATED_SMT)
  add_executable(sched-flow-saturated-smt
    "${PROJECT_SOURCE_DIR}/benchmarks/cpu-workloads/saturated_smt.cpp"
    "${PROJECT_SOURCE_DIR}/benchmarks/cpu-workloads/saturated_avx2.cpp"
    "${PROJECT_SOURCE_DIR}/benchmarks/cpu-workloads/saturated_avx512.cpp")
  set_source_files_properties(
    "${PROJECT_SOURCE_DIR}/benchmarks/cpu-workloads/saturated_avx2.cpp"
    PROPERTIES COMPILE_OPTIONS "-mavx2;-mfma")
  set_source_files_properties(
    "${PROJECT_SOURCE_DIR}/benchmarks/cpu-workloads/saturated_avx512.cpp"
    PROPERTIES COMPILE_OPTIONS "-mavx512f;-mfma")
  target_link_libraries(sched-flow-saturated-smt PRIVATE sched_flow::runtime sched_flow::memory
    sched-flow-operation-control PkgConfig::SchedFlowLiburing)
  target_include_directories(sched-flow-saturated-smt PRIVATE
    "${PROJECT_SOURCE_DIR}/src/runtime"
    "${PROJECT_SOURCE_DIR}/src/cpu/admission"
    "${PROJECT_SOURCE_DIR}/src/cpu/workers"
    "${PROJECT_SOURCE_DIR}/src/cpu/kernels"
    "${PROJECT_SOURCE_DIR}/src/io/uring"
    "${PROJECT_SOURCE_DIR}/src/io/files")
  set_target_properties(sched-flow-saturated-smt PROPERTIES
    CXX_EXTENSIONS OFF CXX_SCAN_FOR_MODULES OFF COMPILE_WARNING_AS_ERROR ON)
  target_compile_options(sched-flow-saturated-smt PRIVATE -Wall -Wextra -Wpedantic)
  add_executable(sched-flow-saturated-controller-test
    "${PROJECT_SOURCE_DIR}/benchmarks/cpu-workloads/saturated_controller_test.cpp")
  target_compile_features(sched-flow-saturated-controller-test PRIVATE cxx_std_23)
  set_target_properties(sched-flow-saturated-controller-test PROPERTIES
    CXX_EXTENSIONS OFF CXX_SCAN_FOR_MODULES OFF COMPILE_WARNING_AS_ERROR ON)
  target_compile_options(sched-flow-saturated-controller-test PRIVATE -Wall -Wextra -Wpedantic)
  add_test(NAME sched-flow.saturated-controller COMMAND sched-flow-saturated-controller-test)
  set_tests_properties(sched-flow.saturated-controller PROPERTIES LABELS unit TIMEOUT 20)
endif()
