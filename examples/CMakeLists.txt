add_executable(sched-flow-hosted-example hosted.cpp)
target_link_libraries(sched-flow-hosted-example PRIVATE sched_flow::core)
set_target_properties(sched-flow-hosted-example PROPERTIES
  CXX_EXTENSIONS OFF
  CXX_SCAN_FOR_MODULES OFF
  COMPILE_WARNING_AS_ERROR ON
)
target_compile_options(sched-flow-hosted-example PRIVATE
  "$<$<CXX_COMPILER_FRONTEND_VARIANT:GNU>:-Wall;-Wextra;-Wpedantic>"
  "$<$<CXX_COMPILER_FRONTEND_VARIANT:MSVC>:/W4>"
)
