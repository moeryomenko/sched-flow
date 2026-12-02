add_library(sched-flow-io STATIC)
add_library(sched_flow::io ALIAS sched-flow-io)
set_target_properties(sched-flow-io PROPERTIES
  EXPORT_NAME io
  CXX_EXTENSIONS OFF
  CXX_SCAN_FOR_MODULES OFF
  COMPILE_WARNING_AS_ERROR ON
  POSITION_INDEPENDENT_CODE ON
)
target_link_libraries(sched-flow-io PUBLIC sched_flow::memory)
target_compile_features(sched-flow-io PUBLIC cxx_std_23)
target_compile_options(sched-flow-io PRIVATE
  "$<$<CXX_COMPILER_FRONTEND_VARIANT:GNU>:-Wall;-Wextra;-Wpedantic;-fno-exceptions>"
  "$<$<CXX_COMPILER_FRONTEND_VARIANT:MSVC>:/W4;/EHs-;/EHc->"
)
target_sources(sched-flow-io
  PRIVATE values.cpp endpoint.cpp
  PUBLIC
    FILE_SET HEADERS
    BASE_DIRS "${PROJECT_SOURCE_DIR}/include"
    FILES
      "${PROJECT_SOURCE_DIR}/include/sched-flow/io.hpp"
      "${PROJECT_SOURCE_DIR}/include/sched-flow/net.hpp"
)
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
  target_sources(sched-flow-io PRIVATE native_endpoint.cpp native_endpoint.hpp)
endif()

option(SCHED_FLOW_BUILD_URING "Build the optional Linux io_uring provider" OFF)
if(SCHED_FLOW_BUILD_URING)
  add_subdirectory(uring)
  add_subdirectory(files)
endif()
