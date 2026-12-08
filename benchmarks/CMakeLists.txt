cmake_minimum_required(VERSION 4.4)
project(SchedFlowBenchmarkTools LANGUAGES CXX)

if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
  add_executable(sched-flow-host-probe host-probe.cpp)
  add_executable(sched-flow-perf-counter perf-counter.cpp)
  foreach(tool IN ITEMS sched-flow-host-probe sched-flow-perf-counter)
    target_compile_features(${tool} PRIVATE cxx_std_23)
    set_target_properties(${tool} PROPERTIES
      CXX_EXTENSIONS OFF
      CXX_SCAN_FOR_MODULES OFF
      COMPILE_WARNING_AS_ERROR ON
    )
    target_compile_options(${tool} PRIVATE -Wall -Wextra -Wpedantic)
  endforeach()
endif()
