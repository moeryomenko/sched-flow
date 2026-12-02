add_executable(sched-flow-net-test sockets.cpp)
target_link_libraries(sched-flow-net-test PRIVATE sched-flow-linux-net)
set_target_properties(sched-flow-net-test PROPERTIES
  CXX_EXTENSIONS OFF
  CXX_SCAN_FOR_MODULES OFF
  COMPILE_WARNING_AS_ERROR ON
)
target_compile_options(sched-flow-net-test PRIVATE -Wall -Wextra -Wpedantic)
add_test(NAME sched-flow.net-sockets COMMAND sched-flow-net-test)
set_tests_properties(sched-flow.net-sockets PROPERTIES LABELS integration TIMEOUT 20)
