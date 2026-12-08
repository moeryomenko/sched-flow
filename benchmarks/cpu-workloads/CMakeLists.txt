cmake_minimum_required(VERSION 4.4)
project(SchedFlowCpuWorkloads LANGUAGES CXX)

find_package(sched-flow CONFIG REQUIRED COMPONENTS runtime)
find_package(Threads REQUIRED)

add_executable(sched-flow-cpu-workloads replay.cpp)
target_link_libraries(sched-flow-cpu-workloads PRIVATE sched_flow::runtime)
target_compile_features(sched-flow-cpu-workloads PRIVATE cxx_std_23)
set_target_properties(sched-flow-cpu-workloads PROPERTIES
  CXX_EXTENSIONS OFF
  CXX_SCAN_FOR_MODULES OFF
  COMPILE_WARNING_AS_ERROR ON
)
target_compile_options(sched-flow-cpu-workloads PRIVATE -Wall -Wextra -Wpedantic)

enable_testing()
add_executable(sched-flow-producer-clock-test producer_clock_test.cpp)
target_compile_features(sched-flow-producer-clock-test PRIVATE cxx_std_23)
set_target_properties(sched-flow-producer-clock-test PROPERTIES
  CXX_EXTENSIONS OFF CXX_SCAN_FOR_MODULES OFF)
target_compile_options(sched-flow-producer-clock-test PRIVATE
  -Wall -Wextra -Wpedantic -UNDEBUG)
add_test(NAME producer-clock COMMAND sched-flow-producer-clock-test)

add_executable(sched-flow-producer-probe producer_probe.cpp)
target_link_libraries(sched-flow-producer-probe PRIVATE sched_flow::runtime Threads::Threads)
target_compile_features(sched-flow-producer-probe PRIVATE cxx_std_23)
set_target_properties(sched-flow-producer-probe PROPERTIES
  CXX_EXTENSIONS OFF CXX_SCAN_FOR_MODULES OFF COMPILE_WARNING_AS_ERROR ON)
target_compile_options(sched-flow-producer-probe PRIVATE -Wall -Wextra -Wpedantic)

add_executable(sched-flow-lifecycle lifecycle.cpp)
target_link_libraries(sched-flow-lifecycle PRIVATE sched_flow::runtime)
target_compile_features(sched-flow-lifecycle PRIVATE cxx_std_23)
set_target_properties(sched-flow-lifecycle PROPERTIES
  CXX_EXTENSIONS OFF
  CXX_SCAN_FOR_MODULES OFF
  COMPILE_WARNING_AS_ERROR ON
)
target_compile_options(sched-flow-lifecycle PRIVATE -Wall -Wextra -Wpedantic)

add_executable(sched-flow-memory-hierarchy memory_hierarchy.cpp)
target_link_libraries(sched-flow-memory-hierarchy PRIVATE Threads::Threads)
target_compile_features(sched-flow-memory-hierarchy PRIVATE cxx_std_23)
set_target_properties(sched-flow-memory-hierarchy PROPERTIES
  CXX_EXTENSIONS OFF
  CXX_SCAN_FOR_MODULES OFF
  COMPILE_WARNING_AS_ERROR ON
)
target_compile_options(sched-flow-memory-hierarchy PRIVATE -Wall -Wextra -Wpedantic)

add_executable(sched-flow-queue-contention queue_contention.cpp)
target_link_libraries(sched-flow-queue-contention PRIVATE
  sched_flow::runtime Threads::Threads)
target_compile_features(sched-flow-queue-contention PRIVATE cxx_std_23)
set_target_properties(sched-flow-queue-contention PROPERTIES
  CXX_EXTENSIONS OFF
  CXX_SCAN_FOR_MODULES OFF
  COMPILE_WARNING_AS_ERROR ON
)
target_compile_options(sched-flow-queue-contention PRIVATE -Wall -Wextra -Wpedantic)

add_executable(sched-flow-scheduler-contention scheduler_contention.cpp)
target_link_libraries(sched-flow-scheduler-contention PRIVATE
  sched_flow::runtime Threads::Threads)
target_compile_features(sched-flow-scheduler-contention PRIVATE cxx_std_23)
set_target_properties(sched-flow-scheduler-contention PROPERTIES
  CXX_EXTENSIONS OFF
  CXX_SCAN_FOR_MODULES OFF
  COMPILE_WARNING_AS_ERROR ON
)
target_compile_options(sched-flow-scheduler-contention PRIVATE -Wall -Wextra -Wpedantic)

include(../adapter-identity.cmake)
sched_flow_bench_identity(sched-flow-cpu-workloads)

# The bound development fixture uses private source headers with the same
# installed runtime archives as the other adapters.
if(DEFINED SCHED_FLOW_BENCH_BINDING)
  add_executable(sched-flow-smt-replay smt.cpp)
  target_link_libraries(sched-flow-smt-replay PRIVATE sched_flow::runtime)
  target_compile_features(sched-flow-smt-replay PRIVATE cxx_std_23)
  target_include_directories(sched-flow-smt-replay PRIVATE
    ../../src/runtime ../../src/cpu/admission ../../src/cpu/workers
    ../../src/cpu/kernels ../../src/io/uring ../../src/io/files ../../src/control)
  set_target_properties(sched-flow-smt-replay PROPERTIES
    CXX_EXTENSIONS OFF CXX_SCAN_FOR_MODULES OFF COMPILE_WARNING_AS_ERROR ON)
  target_compile_options(sched-flow-smt-replay PRIVATE -Wall -Wextra -Wpedantic)
  sched_flow_bench_identity(sched-flow-smt-replay)
endif()

add_executable(sched-flow-integrated-dag integrated_dag.cpp)
target_link_libraries(sched-flow-integrated-dag PRIVATE sched_flow::runtime Threads::Threads)
target_compile_features(sched-flow-integrated-dag PRIVATE cxx_std_23)
set_target_properties(sched-flow-integrated-dag PROPERTIES
  CXX_EXTENSIONS OFF CXX_SCAN_FOR_MODULES OFF COMPILE_WARNING_AS_ERROR ON)
target_compile_options(sched-flow-integrated-dag PRIVATE -Wall -Wextra -Wpedantic)

set(SCHED_FLOW_TBB_REFERENCE_VERSION "" CACHE STRING "Exact installed oneTBB version")
if(SCHED_FLOW_TBB_REFERENCE_VERSION AND CMAKE_SYSTEM_NAME STREQUAL "Linux")
  find_package(PkgConfig REQUIRED)
  pkg_check_modules(OneTBB REQUIRED IMPORTED_TARGET "tbb=${SCHED_FLOW_TBB_REFERENCE_VERSION}")
  foreach(reference IN ITEMS sched-flow onetbb)
    add_executable(sched-flow-scheduler-${reference} scheduler_reference.cpp)
    target_compile_features(sched-flow-scheduler-${reference} PRIVATE cxx_std_23)
    target_compile_options(sched-flow-scheduler-${reference} PRIVATE -Wall -Wextra -Wpedantic)
    target_link_libraries(sched-flow-scheduler-${reference} PRIVATE Threads::Threads)
    set_target_properties(sched-flow-scheduler-${reference} PROPERTIES
      CXX_EXTENSIONS OFF CXX_SCAN_FOR_MODULES OFF COMPILE_WARNING_AS_ERROR ON)
  endforeach()
  target_compile_definitions(sched-flow-scheduler-sched-flow PRIVATE
    SCHED_FLOW_REFERENCE_VERSION="installed-package")
  target_link_libraries(sched-flow-scheduler-sched-flow PRIVATE sched_flow::runtime)
  target_compile_definitions(sched-flow-scheduler-onetbb PRIVATE
    SCHED_FLOW_COMPARE_TBB SCHED_FLOW_REFERENCE_VERSION="${OneTBB_VERSION}")
  target_link_libraries(sched-flow-scheduler-onetbb PRIVATE PkgConfig::OneTBB ${CMAKE_DL_LIBS})
endif()

set(SCHED_FLOW_HIGHWAY_REFERENCE_VERSION "" CACHE STRING "Exact installed Highway version")
if(SCHED_FLOW_HIGHWAY_REFERENCE_VERSION AND CMAKE_SYSTEM_NAME STREQUAL "Linux"
   AND CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|amd64|AMD64)$")
  find_package(PkgConfig REQUIRED)
  pkg_check_modules(Highway REQUIRED IMPORTED_TARGET "libhwy=${SCHED_FLOW_HIGHWAY_REFERENCE_VERSION}")
  foreach(reference IN ITEMS sched-flow highway)
    add_executable(sched-flow-vector-${reference} vector_reference.cpp)
    target_compile_features(sched-flow-vector-${reference} PRIVATE cxx_std_23)
    target_compile_options(sched-flow-vector-${reference} PRIVATE
      -Wall -Wextra -Wpedantic -ffp-contract=off)
    target_link_libraries(sched-flow-vector-${reference} PRIVATE Threads::Threads)
    set_target_properties(sched-flow-vector-${reference} PROPERTIES
      CXX_EXTENSIONS OFF CXX_SCAN_FOR_MODULES OFF COMPILE_WARNING_AS_ERROR ON)
  endforeach()
  target_compile_definitions(sched-flow-vector-sched-flow PRIVATE
    SCHED_FLOW_REFERENCE_VERSION="installed-package")
  target_link_libraries(sched-flow-vector-sched-flow PRIVATE sched_flow::runtime)
  target_sources(sched-flow-vector-highway PRIVATE highway_affine.cpp)
  target_include_directories(sched-flow-vector-highway PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}")
  target_compile_definitions(sched-flow-vector-highway PRIVATE
    SCHED_FLOW_COMPARE_HIGHWAY SCHED_FLOW_REFERENCE_VERSION="${Highway_VERSION}")
  target_link_libraries(sched-flow-vector-highway PRIVATE PkgConfig::Highway ${CMAKE_DL_LIBS})
endif()
