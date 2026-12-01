add_executable(sched-flow-stop-test stop.cpp)
target_link_libraries(sched-flow-stop-test PRIVATE sched_flow::core)
set_target_properties(sched-flow-stop-test PROPERTIES
  CXX_EXTENSIONS OFF
  CXX_SCAN_FOR_MODULES OFF
  COMPILE_WARNING_AS_ERROR ON
)
target_compile_options(sched-flow-stop-test PRIVATE
  "$<$<CXX_COMPILER_FRONTEND_VARIANT:GNU>:-Wall;-Wextra;-Wpedantic>"
  "$<$<CXX_COMPILER_FRONTEND_VARIANT:MSVC>:/W4>"
)

add_test(NAME sched-flow.stop COMMAND sched-flow-stop-test)
set_tests_properties(sched-flow.stop PROPERTIES LABELS unit TIMEOUT 20)
