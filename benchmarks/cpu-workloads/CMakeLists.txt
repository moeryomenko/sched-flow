cmake_minimum_required(VERSION 4.4)
project(SchedFlowCpuWorkloads LANGUAGES CXX)

find_package(sched-flow CONFIG REQUIRED COMPONENTS runtime)

add_executable(sched-flow-cpu-workloads replay.cpp)
target_link_libraries(sched-flow-cpu-workloads PRIVATE sched_flow::runtime)
target_compile_features(sched-flow-cpu-workloads PRIVATE cxx_std_23)
set_target_properties(sched-flow-cpu-workloads PROPERTIES
  CXX_EXTENSIONS OFF
  CXX_SCAN_FOR_MODULES OFF
  COMPILE_WARNING_AS_ERROR ON
)
target_compile_options(sched-flow-cpu-workloads PRIVATE -Wall -Wextra -Wpedantic)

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
