find_package(Threads REQUIRED)

add_executable(sched-flow-operation-control-test operation_control.cpp)
target_link_libraries(sched-flow-operation-control-test PRIVATE
  sched-flow-operation-control Threads::Threads
)
set_target_properties(sched-flow-operation-control-test PROPERTIES
  CXX_EXTENSIONS OFF
  CXX_SCAN_FOR_MODULES OFF
  COMPILE_WARNING_AS_ERROR ON
)
target_compile_options(sched-flow-operation-control-test PRIVATE
  "$<$<CXX_COMPILER_FRONTEND_VARIANT:GNU>:-Wall;-Wextra;-Wpedantic>"
  "$<$<CXX_COMPILER_FRONTEND_VARIANT:MSVC>:/W4>"
)

add_test(NAME sched-flow.control.interleavings
  COMMAND sched-flow-operation-control-test interleavings)
add_test(NAME sched-flow.control.races
  COMMAND sched-flow-operation-control-test races)
set_tests_properties(sched-flow.control.interleavings sched-flow.control.races
  PROPERTIES LABELS unit TIMEOUT 20)

add_executable(sched-flow-callback-retirement-test callback_retirement.cpp)
target_link_libraries(sched-flow-callback-retirement-test PRIVATE
  sched-flow-operation-control
)
set_target_properties(sched-flow-callback-retirement-test PROPERTIES
  CXX_EXTENSIONS OFF
  CXX_SCAN_FOR_MODULES OFF
  COMPILE_WARNING_AS_ERROR ON
)
target_compile_options(sched-flow-callback-retirement-test PRIVATE
  "$<$<CXX_COMPILER_FRONTEND_VARIANT:GNU>:-Wall;-Wextra;-Wpedantic>"
  "$<$<CXX_COMPILER_FRONTEND_VARIANT:MSVC>:/W4>"
)
add_test(NAME sched-flow.control.callback-retirement
  COMMAND sched-flow-callback-retirement-test)
set_tests_properties(sched-flow.control.callback-retirement
  PROPERTIES LABELS unit TIMEOUT 20)
