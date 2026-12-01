add_library(sched-flow-hosted STATIC fabric.cpp hosted.cpp)
add_library(sched_flow::hosted ALIAS sched-flow-hosted)
set_target_properties(sched-flow-hosted PROPERTIES
  EXPORT_NAME hosted
  CXX_EXTENSIONS OFF
  CXX_SCAN_FOR_MODULES OFF
  COMPILE_WARNING_AS_ERROR ON
  POSITION_INDEPENDENT_CODE ON
)
target_link_libraries(sched-flow-hosted
  PUBLIC sched-flow sched-flow-memory
  PRIVATE $<BUILD_INTERFACE:sched-flow-cpu-admission>
)
target_include_directories(sched-flow-hosted PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}")
target_compile_options(sched-flow-hosted PRIVATE
  "$<$<CXX_COMPILER_FRONTEND_VARIANT:GNU>:-Wall;-Wextra;-Wpedantic>"
  "$<$<CXX_COMPILER_FRONTEND_VARIANT:MSVC>:/W4>"
)
add_subdirectory(../kernels kernels)
