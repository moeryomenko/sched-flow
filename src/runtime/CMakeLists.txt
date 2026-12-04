add_library(sched-flow-runtime STATIC
  runtime.cpp file_transform.cpp managed_flow.cpp provider.cpp metrics/hardware.cpp
  metrics/metrics.cpp policy/prefetch.cpp)
add_library(sched_flow::runtime ALIAS sched-flow-runtime)
set_target_properties(sched-flow-runtime PROPERTIES
  EXPORT_NAME runtime
  CXX_EXTENSIONS OFF
  CXX_SCAN_FOR_MODULES OFF
  COMPILE_WARNING_AS_ERROR ON
  POSITION_INDEPENDENT_CODE ON
)
target_compile_options(sched-flow-runtime PRIVATE
  -Wall -Wextra -Wpedantic -fno-exceptions)
target_include_directories(sched-flow-runtime PRIVATE
  . ../cpu/admission ../cpu/workers ../cpu/kernels ../io/uring ../io/files
)
target_link_libraries(sched-flow-runtime
  PUBLIC sched_flow::hosted sched_flow::linux_uring sched_flow::flow
         sched_flow::extensions
  PRIVATE PkgConfig::SchedFlowLiburing
          "$<BUILD_LOCAL_INTERFACE:sched-flow-operation-control>"
)
target_sources(sched-flow-runtime
  PRIVATE development_smt.hpp state.hpp metrics/metrics.hpp policy/prefetch.hpp
  PUBLIC
    FILE_SET HEADERS
    BASE_DIRS "${PROJECT_SOURCE_DIR}/include"
    FILES "${PROJECT_SOURCE_DIR}/include/sched-flow/runtime.hpp"
          "${PROJECT_SOURCE_DIR}/include/sched-flow/runtime-provider.hpp"
          "${PROJECT_SOURCE_DIR}/include/sched-flow/provider.h"
          "${PROJECT_SOURCE_DIR}/include/sched-flow/detail/observation.hpp"
)
