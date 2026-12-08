cmake_minimum_required(VERSION 4.4)
project(SchedFlowIoWorkloads LANGUAGES CXX)

find_package(sched-flow CONFIG REQUIRED COMPONENTS runtime linux_uring)
find_package(Threads REQUIRED)

add_executable(sched-flow-io-workloads main.cpp file.cpp tcp.cpp)
target_link_libraries(sched-flow-io-workloads PRIVATE
  sched_flow::runtime sched_flow::linux_uring Threads::Threads)
target_compile_features(sched-flow-io-workloads PRIVATE cxx_std_23)
set_target_properties(sched-flow-io-workloads PROPERTIES
  CXX_EXTENSIONS OFF
  CXX_SCAN_FOR_MODULES OFF
  COMPILE_WARNING_AS_ERROR ON
)
target_compile_options(sched-flow-io-workloads PRIVATE -Wall -Wextra -Wpedantic)

add_executable(sched-flow-storage-reference storage.cpp)
target_link_libraries(sched-flow-storage-reference PRIVATE
  PkgConfig::SchedFlowLiburing)
target_compile_features(sched-flow-storage-reference PRIVATE cxx_std_23)
set_target_properties(sched-flow-storage-reference PROPERTIES
  CXX_EXTENSIONS OFF
  CXX_SCAN_FOR_MODULES OFF
  COMPILE_WARNING_AS_ERROR ON
)
target_compile_options(sched-flow-storage-reference PRIVATE
  -Wall -Wextra -Wpedantic)

include(../adapter-identity.cmake)
sched_flow_bench_identity(sched-flow-io-workloads)
