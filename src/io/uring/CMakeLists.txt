if(NOT CMAKE_SYSTEM_NAME STREQUAL "Linux")
  message(FATAL_ERROR "SCHED_FLOW_BUILD_URING requires Linux.")
endif()

set(SCHED_FLOW_LIBURING_VERSION "" CACHE STRING "Exact installed liburing major.minor")
if(NOT SCHED_FLOW_LIBURING_VERSION MATCHES "^([0-9]+)\\.([0-9]+)$")
  message(FATAL_ERROR "Set SCHED_FLOW_LIBURING_VERSION to the exact installed liburing major.minor.")
endif()
set(uring_major "${CMAKE_MATCH_1}")
set(uring_minor "${CMAKE_MATCH_2}")
find_package(PkgConfig REQUIRED)
pkg_check_modules(SchedFlowLiburing REQUIRED IMPORTED_TARGET GLOBAL
  "liburing=${SCHED_FLOW_LIBURING_VERSION}")
find_package(Threads REQUIRED)

configure_file(baseline.hpp.in "${PROJECT_BINARY_DIR}/private/uring/baseline.hpp" @ONLY)
add_library(sched-flow-linux-uring STATIC native.cpp registration.cpp ring.cpp
                                        accept/probe.cpp receive/probe.cpp
                                        device/block_discard.cpp device/commands.cpp)
add_library(sched_flow::linux_uring ALIAS sched-flow-linux-uring)
set_target_properties(sched-flow-linux-uring PROPERTIES
  EXPORT_NAME linux_uring
  CXX_EXTENSIONS OFF
  CXX_SCAN_FOR_MODULES OFF
  COMPILE_WARNING_AS_ERROR ON
  POSITION_INDEPENDENT_CODE ON
)
target_include_directories(sched-flow-linux-uring PRIVATE
  "${CMAKE_CURRENT_SOURCE_DIR}" "${PROJECT_BINARY_DIR}/private/uring")
target_compile_features(sched-flow-linux-uring PUBLIC cxx_std_23)
target_compile_options(sched-flow-linux-uring PRIVATE -Wall -Wextra -Wpedantic)
target_compile_definitions(sched-flow-linux-uring PRIVATE
  "SCHED_FLOW_URING_MAJOR=${uring_major}"
  "SCHED_FLOW_URING_MINOR=${uring_minor}"
)
target_link_libraries(sched-flow-linux-uring
  PUBLIC sched_flow::io
  PRIVATE PkgConfig::SchedFlowLiburing Threads::Threads
          "$<BUILD_LOCAL_INTERFACE:sched-flow-operation-control>"
)
