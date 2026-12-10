add_library(sched-flow-hosted STATIC hosted.cpp)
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

add_library(sched-flow-fabric OBJECT fabric.cpp)
set_target_properties(sched-flow-fabric PROPERTIES
  CXX_EXTENSIONS OFF
  CXX_SCAN_FOR_MODULES OFF
  COMPILE_WARNING_AS_ERROR ON
  POSITION_INDEPENDENT_CODE ON
)
target_link_libraries(sched-flow-fabric PRIVATE
  sched-flow sched-flow-memory sched-flow-cpu-admission
)
target_include_directories(sched-flow-fabric PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}")
target_compile_options(sched-flow-fabric PRIVATE
  "$<$<CXX_COMPILER_FRONTEND_VARIANT:GNU>:-Wall;-Wextra;-Wpedantic>"
  "$<$<CXX_COMPILER_FRONTEND_VARIANT:MSVC>:/W4>"
)
if(SCHED_FLOW_PERF_OBS_02)
  target_compile_definitions(sched-flow-fabric PRIVATE SCHED_FLOW_PERF_OBS_02)
endif()
target_sources(sched-flow-hosted PRIVATE $<TARGET_OBJECTS:sched-flow-fabric>)

# Keep both public names on the same worker fabric and kernel registry.
add_library(sched-flow-cpu INTERFACE)
add_library(sched_flow::cpu ALIAS sched-flow-cpu)
set_target_properties(sched-flow-cpu PROPERTIES EXPORT_NAME cpu)
target_link_libraries(sched-flow-cpu INTERFACE sched-flow-hosted)
