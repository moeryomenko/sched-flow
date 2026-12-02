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
pkg_check_modules(URING REQUIRED IMPORTED_TARGET "liburing=${SCHED_FLOW_LIBURING_VERSION}")
find_package(Threads REQUIRED)

add_library(sched-flow-linux-uring STATIC native.cpp ring.cpp)
set_target_properties(sched-flow-linux-uring PROPERTIES
  CXX_EXTENSIONS OFF
  CXX_SCAN_FOR_MODULES OFF
  COMPILE_WARNING_AS_ERROR ON
  POSITION_INDEPENDENT_CODE ON
)
target_include_directories(sched-flow-linux-uring PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}")
target_compile_features(sched-flow-linux-uring PUBLIC cxx_std_23)
target_compile_options(sched-flow-linux-uring PRIVATE -Wall -Wextra -Wpedantic)
target_compile_definitions(sched-flow-linux-uring PRIVATE
  "SCHED_FLOW_URING_MAJOR=${uring_major}"
  "SCHED_FLOW_URING_MINOR=${uring_minor}"
)
target_link_libraries(sched-flow-linux-uring
  PUBLIC PkgConfig::URING sched_flow::io sched-flow-operation-control
  PRIVATE Threads::Threads
)
