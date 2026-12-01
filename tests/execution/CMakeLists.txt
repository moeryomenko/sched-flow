add_executable(sched-flow-execution-test execution.cpp)
target_link_libraries(sched-flow-execution-test PRIVATE sched_flow::core)
set_target_properties(sched-flow-execution-test PROPERTIES
  CXX_EXTENSIONS OFF
  CXX_SCAN_FOR_MODULES OFF
  COMPILE_WARNING_AS_ERROR ON
)
target_compile_options(sched-flow-execution-test PRIVATE
  "$<$<CXX_COMPILER_FRONTEND_VARIANT:GNU>:-Wall;-Wextra;-Wpedantic>"
  "$<$<CXX_COMPILER_FRONTEND_VARIANT:MSVC>:/W4>"
)

add_test(NAME sched-flow.execution COMMAND sched-flow-execution-test)
set_tests_properties(sched-flow.execution PROPERTIES LABELS unit TIMEOUT 10)
