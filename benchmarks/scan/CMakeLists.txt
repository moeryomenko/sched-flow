cmake_minimum_required(VERSION 4.4)
project(SchedFlowScan LANGUAGES CXX)

find_package(sched-flow CONFIG REQUIRED COMPONENTS runtime)

add_executable(sched-flow-scan scan.cpp)
target_link_libraries(sched-flow-scan PRIVATE sched_flow::runtime)
target_compile_features(sched-flow-scan PRIVATE cxx_std_23)
set_target_properties(sched-flow-scan PROPERTIES
  CXX_EXTENSIONS OFF
  CXX_SCAN_FOR_MODULES OFF
  COMPILE_WARNING_AS_ERROR ON
)
target_compile_options(sched-flow-scan PRIVATE -Wall -Wextra -Wpedantic)

include(../adapter-identity.cmake)
sched_flow_bench_identity(sched-flow-scan)
