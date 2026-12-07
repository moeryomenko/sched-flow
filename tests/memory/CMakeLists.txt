find_package(Threads REQUIRED)

add_executable(sched-flow-memory-test account.cpp)
target_link_libraries(sched-flow-memory-test PRIVATE sched_flow::memory Threads::Threads)
set_target_properties(sched-flow-memory-test PROPERTIES
  CXX_EXTENSIONS OFF
  CXX_SCAN_FOR_MODULES OFF
  COMPILE_WARNING_AS_ERROR ON
)
target_compile_options(sched-flow-memory-test PRIVATE
  "$<$<CXX_COMPILER_FRONTEND_VARIANT:GNU>:-Wall;-Wextra;-Wpedantic>"
  "$<$<CXX_COMPILER_FRONTEND_VARIANT:MSVC>:/W4>"
)
add_test(NAME sched-flow.memory COMMAND sched-flow-memory-test)
set_tests_properties(sched-flow.memory PROPERTIES LABELS "unit;integration" TIMEOUT 20)

add_executable(sched-flow-arena-test arena.cpp)
target_link_libraries(sched-flow-arena-test PRIVATE sched_flow::memory Threads::Threads)
set_target_properties(sched-flow-arena-test PROPERTIES
  CXX_EXTENSIONS OFF
  CXX_SCAN_FOR_MODULES OFF
  COMPILE_WARNING_AS_ERROR ON
)
target_compile_options(sched-flow-arena-test PRIVATE
  "$<$<CXX_COMPILER_FRONTEND_VARIANT:GNU>:-Wall;-Wextra;-Wpedantic>"
  "$<$<CXX_COMPILER_FRONTEND_VARIANT:MSVC>:/W4>"
)
add_test(NAME sched-flow.arena COMMAND sched-flow-arena-test)
set_tests_properties(sched-flow.arena PROPERTIES LABELS "unit;integration" TIMEOUT 20)

get_property(consumer_multi_config GLOBAL PROPERTY GENERATOR_IS_MULTI_CONFIG)
add_test(NAME sched-flow.memory-installed-consumer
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
set_tests_properties(sched-flow.memory-installed-consumer PROPERTIES LABELS consumer TIMEOUT 180)

add_executable(sched-flow-resource-test resource.cpp)
target_link_libraries(sched-flow-resource-test PRIVATE sched_flow::memory)
set_target_properties(sched-flow-resource-test PROPERTIES CXX_EXTENSIONS OFF CXX_SCAN_FOR_MODULES OFF)
add_test(NAME sched-flow.memory-resource COMMAND sched-flow-resource-test)
set_tests_properties(sched-flow.memory-resource PROPERTIES LABELS unit TIMEOUT 20)

if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
  target_compile_definitions(sched-flow-resource-test PRIVATE SCHED_FLOW_TEST_LINUX_VM)
  add_executable(sched-flow-extent-test extent.cpp)
  target_link_libraries(sched-flow-extent-test PRIVATE sched_flow::memory)
  set_target_properties(sched-flow-extent-test PROPERTIES
    CXX_EXTENSIONS OFF CXX_SCAN_FOR_MODULES OFF COMPILE_WARNING_AS_ERROR ON)
  target_compile_options(sched-flow-extent-test PRIVATE
    "$<$<CXX_COMPILER_FRONTEND_VARIANT:GNU>:-Wall;-Wextra;-Wpedantic>"
    "$<$<CXX_COMPILER_FRONTEND_VARIANT:MSVC>:/W4>")
  add_test(NAME sched-flow.extent COMMAND sched-flow-extent-test)
  set_tests_properties(sched-flow.extent PROPERTIES LABELS unit TIMEOUT 20)

  add_executable(sched-flow-linux-vm-test virtual_memory.cpp)
  target_link_libraries(sched-flow-linux-vm-test PRIVATE sched_flow::memory)
  set_target_properties(sched-flow-linux-vm-test PROPERTIES
    CXX_EXTENSIONS OFF CXX_SCAN_FOR_MODULES OFF COMPILE_WARNING_AS_ERROR ON)
  target_compile_options(sched-flow-linux-vm-test PRIVATE
    "$<$<CXX_COMPILER_FRONTEND_VARIANT:GNU>:-Wall;-Wextra;-Wpedantic>"
    "$<$<CXX_COMPILER_FRONTEND_VARIANT:MSVC>:/W4>")
  add_test(NAME sched-flow.linux-vm COMMAND sched-flow-linux-vm-test)
  set_tests_properties(sched-flow.linux-vm PROPERTIES LABELS unit TIMEOUT 20)
endif()

add_executable(sched-flow-slab-test slab.cpp)
target_compile_features(sched-flow-slab-test PRIVATE cxx_std_23)
target_link_libraries(sched-flow-slab-test PRIVATE Threads::Threads)
set_target_properties(sched-flow-slab-test PROPERTIES CXX_EXTENSIONS OFF CXX_SCAN_FOR_MODULES OFF COMPILE_WARNING_AS_ERROR ON)
target_compile_options(sched-flow-slab-test PRIVATE
  "$<$<CXX_COMPILER_FRONTEND_VARIANT:GNU>:-Wall;-Wextra;-Wpedantic>"
  "$<$<CXX_COMPILER_FRONTEND_VARIANT:MSVC>:/W4>")
add_test(NAME sched-flow.slab COMMAND sched-flow-slab-test)
set_tests_properties(sched-flow.slab PROPERTIES LABELS unit TIMEOUT 20)

if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
  add_executable(sched-flow-worker-heap-test worker_heap.cpp)
  target_link_libraries(sched-flow-worker-heap-test PRIVATE sched_flow::memory Threads::Threads)
  set_target_properties(sched-flow-worker-heap-test PROPERTIES CXX_EXTENSIONS OFF CXX_SCAN_FOR_MODULES OFF COMPILE_WARNING_AS_ERROR ON)
  target_compile_options(sched-flow-worker-heap-test PRIVATE "$<$<CXX_COMPILER_FRONTEND_VARIANT:GNU>:-Wall;-Wextra;-Wpedantic>")
  add_test(NAME sched-flow.worker-heap COMMAND sched-flow-worker-heap-test)
  set_tests_properties(sched-flow.worker-heap PROPERTIES LABELS unit TIMEOUT 20)
endif()

add_executable(sched-flow-region-test region.cpp)
target_link_libraries(sched-flow-region-test PRIVATE sched_flow::memory)
set_target_properties(sched-flow-region-test PROPERTIES CXX_EXTENSIONS OFF CXX_SCAN_FOR_MODULES OFF)
add_test(NAME sched-flow.region COMMAND sched-flow-region-test)
set_tests_properties(sched-flow.region PROPERTIES LABELS unit TIMEOUT 20)

add_executable(sched-flow-vector-test vector.cpp)
target_link_libraries(sched-flow-vector-test PRIVATE sched_flow::memory)
set_target_properties(sched-flow-vector-test PROPERTIES CXX_EXTENSIONS OFF CXX_SCAN_FOR_MODULES OFF)
add_test(NAME sched-flow.vector COMMAND sched-flow-vector-test)
set_tests_properties(sched-flow.vector PROPERTIES LABELS unit TIMEOUT 20)

add_executable(sched-flow-object-pool-test object_pool.cpp)
target_link_libraries(sched-flow-object-pool-test PRIVATE sched_flow::memory)
set_target_properties(sched-flow-object-pool-test PROPERTIES CXX_EXTENSIONS OFF CXX_SCAN_FOR_MODULES OFF)
add_test(NAME sched-flow.object-pool COMMAND sched-flow-object-pool-test)
set_tests_properties(sched-flow.object-pool PROPERTIES LABELS unit TIMEOUT 20)

add_executable(sched-flow-worker-resource-test worker_resource.cpp)
target_link_libraries(sched-flow-worker-resource-test PRIVATE sched_flow::memory Threads::Threads)
set_target_properties(sched-flow-worker-resource-test PROPERTIES CXX_EXTENSIONS OFF CXX_SCAN_FOR_MODULES OFF)
add_test(NAME sched-flow.worker-resource COMMAND sched-flow-worker-resource-test)
set_tests_properties(sched-flow.worker-resource PROPERTIES LABELS "unit;integration" TIMEOUT 20)

add_executable(sched-flow-memory-execution-test execution.cpp)
target_link_libraries(sched-flow-memory-execution-test PRIVATE sched_flow::memory sched_flow::extensions sched_flow::hosted)
set_target_properties(sched-flow-memory-execution-test PROPERTIES CXX_EXTENSIONS OFF CXX_SCAN_FOR_MODULES OFF)
add_test(NAME sched-flow.memory-execution COMMAND sched-flow-memory-execution-test)
set_tests_properties(sched-flow.memory-execution PROPERTIES LABELS "unit;integration" TIMEOUT 20)

add_executable(sched-flow-capacity-controller-test capacity_controller.cpp)
target_link_libraries(sched-flow-capacity-controller-test PRIVATE sched_flow::memory)
set_target_properties(sched-flow-capacity-controller-test PROPERTIES CXX_EXTENSIONS OFF CXX_SCAN_FOR_MODULES OFF COMPILE_WARNING_AS_ERROR ON)
target_compile_options(sched-flow-capacity-controller-test PRIVATE
  "$<$<CXX_COMPILER_FRONTEND_VARIANT:GNU>:-Wall;-Wextra;-Wpedantic>"
  "$<$<CXX_COMPILER_FRONTEND_VARIANT:MSVC>:/W4>")
add_test(NAME sched-flow.capacity-controller COMMAND sched-flow-capacity-controller-test)
set_tests_properties(sched-flow.capacity-controller PROPERTIES LABELS unit TIMEOUT 20)

add_executable(sched-flow-cache-budget-test cache_budget.cpp)
target_link_libraries(sched-flow-cache-budget-test PRIVATE sched_flow::memory)
set_target_properties(sched-flow-cache-budget-test PROPERTIES CXX_EXTENSIONS OFF CXX_SCAN_FOR_MODULES OFF)
add_test(NAME sched-flow.cache-budget COMMAND sched-flow-cache-budget-test)
set_tests_properties(sched-flow.cache-budget PROPERTIES LABELS unit TIMEOUT 20)

add_executable(sched-flow-credit-ledger-test credit_ledger.cpp)
target_link_libraries(sched-flow-credit-ledger-test PRIVATE sched_flow::memory)
set_target_properties(sched-flow-credit-ledger-test PROPERTIES CXX_EXTENSIONS OFF CXX_SCAN_FOR_MODULES OFF)
add_test(NAME sched-flow.credit-ledger COMMAND sched-flow-credit-ledger-test)
set_tests_properties(sched-flow.credit-ledger PROPERTIES LABELS unit TIMEOUT 20)

add_executable(sched-flow-adaptive-epoch-test adaptive_epoch.cpp)
target_link_libraries(sched-flow-adaptive-epoch-test PRIVATE sched_flow::memory sched_flow::hosted)
set_target_properties(sched-flow-adaptive-epoch-test PROPERTIES CXX_EXTENSIONS OFF CXX_SCAN_FOR_MODULES OFF)
add_test(NAME sched-flow.adaptive-epoch COMMAND sched-flow-adaptive-epoch-test)
set_tests_properties(sched-flow.adaptive-epoch PROPERTIES LABELS unit TIMEOUT 20)
