add_executable(sched-flow-hosted-test hosted.cpp)
target_link_libraries(sched-flow-hosted-test PRIVATE sched_flow::core)
set_target_properties(sched-flow-hosted-test PROPERTIES
  CXX_EXTENSIONS OFF
  CXX_SCAN_FOR_MODULES OFF
  COMPILE_WARNING_AS_ERROR ON
)
target_compile_options(sched-flow-hosted-test PRIVATE
  "$<$<CXX_COMPILER_FRONTEND_VARIANT:GNU>:-Wall;-Wextra;-Wpedantic>"
  "$<$<CXX_COMPILER_FRONTEND_VARIANT:MSVC>:/W4>"
)

add_test(NAME sched-flow.hosted COMMAND sched-flow-hosted-test)
set_tests_properties(sched-flow.hosted PROPERTIES LABELS unit TIMEOUT 10)
