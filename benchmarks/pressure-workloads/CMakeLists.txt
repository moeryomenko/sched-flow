cmake_minimum_required(VERSION 4.4)
project(SchedFlowPressureWorkloads LANGUAGES CXX)

find_package(sched-flow CONFIG REQUIRED COMPONENTS runtime)

add_executable(sched-flow-pressure main.cpp cancel.cpp memory.cpp shutdown.cpp)
target_link_libraries(sched-flow-pressure PRIVATE sched_flow::runtime)
target_compile_features(sched-flow-pressure PRIVATE cxx_std_23)
set_target_properties(sched-flow-pressure PROPERTIES
  CXX_EXTENSIONS OFF
  CXX_SCAN_FOR_MODULES OFF
  COMPILE_WARNING_AS_ERROR ON
)
target_compile_options(sched-flow-pressure PRIVATE -Wall -Wextra -Wpedantic)

include(../adapter-identity.cmake)
sched_flow_bench_identity(sched-flow-pressure)
