find_package(Threads REQUIRED)

option(SCHED_FLOW_PERF_OBS_02 "Build private PERF-OBS-02 counters" OFF)

add_library(sched-flow-memory STATIC)
if(SCHED_FLOW_PERF_OBS_02)
  if(NOT CMAKE_SYSTEM_NAME STREQUAL "Linux" OR
     NOT CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|amd64|AMD64)$")
    message(FATAL_ERROR "PERF-OBS-02 counters require Linux x86-64")
  endif()
  target_sources(sched-flow-memory PRIVATE diagnostic/perf.cpp)
  target_compile_definitions(sched-flow-memory PRIVATE SCHED_FLOW_PERF_OBS_02)
endif()
add_library(sched_flow::memory ALIAS sched-flow-memory)
set_target_properties(sched-flow-memory PROPERTIES
  EXPORT_NAME memory
  CXX_EXTENSIONS OFF
  CXX_SCAN_FOR_MODULES OFF
  COMPILE_WARNING_AS_ERROR ON
  POSITION_INDEPENDENT_CODE ON
)
target_link_libraries(sched-flow-memory
  PUBLIC sched_flow::core
  PRIVATE Threads::Threads
)
target_compile_features(sched-flow-memory PUBLIC cxx_std_23)
target_compile_options(sched-flow-memory PRIVATE
  "$<$<CXX_COMPILER_FRONTEND_VARIANT:GNU>:-Wall;-Wextra;-Wpedantic;-fno-exceptions>"
  "$<$<CXX_COMPILER_FRONTEND_VARIANT:MSVC>:/W4;/EHs-;/EHc->"
)
target_sources(sched-flow-memory
  PRIVATE cache_budget.cpp account.cpp adaptive.cpp adaptive_epoch.cpp arena.cpp arena_native.cpp capacity_controller.cpp credit_ledger.cpp resource.cpp region.cpp vector.cpp worker.cpp
  PUBLIC
    FILE_SET HEADERS
    BASE_DIRS "${PROJECT_SOURCE_DIR}/include"
    FILES "${PROJECT_SOURCE_DIR}/include/sched-flow/memory.hpp"
          "${PROJECT_SOURCE_DIR}/include/sched-flow/memory/adaptive.hpp"
          "${PROJECT_SOURCE_DIR}/include/sched-flow/memory/cache_budget.hpp"
          "${PROJECT_SOURCE_DIR}/include/sched-flow/memory/resource.hpp"
          "${PROJECT_SOURCE_DIR}/include/sched-flow/memory/object_pool.hpp"
          "${PROJECT_SOURCE_DIR}/include/sched-flow/memory/execution.hpp"
          "${PROJECT_SOURCE_DIR}/include/sched-flow/memory/region.hpp"
          "${PROJECT_SOURCE_DIR}/include/sched-flow/memory/vector.hpp"
          "${PROJECT_SOURCE_DIR}/include/sched-flow/memory/worker.hpp"
)

set_source_files_properties(adaptive.cpp cache_budget.cpp resource.cpp worker.cpp PROPERTIES COMPILE_OPTIONS
  "$<$<CXX_COMPILER_FRONTEND_VARIANT:GNU>:-fexceptions>;$<$<CXX_COMPILER_FRONTEND_VARIANT:MSVC>:/EHsc>"
)

if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
  target_compile_definitions(sched-flow-memory PRIVATE SCHED_FLOW_MEMORY_LINUX_VM)
  target_sources(sched-flow-memory PRIVATE linux/virtual_memory.cpp linux/extent.cpp)
endif()
