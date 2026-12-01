find_package(Threads REQUIRED)

add_executable(sched-flow-cpu-admission-test admission.cpp)
target_link_libraries(sched-flow-cpu-admission-test PRIVATE
  sched-flow-cpu-admission Threads::Threads
)
set_target_properties(sched-flow-cpu-admission-test PROPERTIES
  CXX_EXTENSIONS OFF
  CXX_SCAN_FOR_MODULES OFF
  COMPILE_WARNING_AS_ERROR ON
)
target_compile_options(sched-flow-cpu-admission-test PRIVATE
  "$<$<CXX_COMPILER_FRONTEND_VARIANT:GNU>:-Wall;-Wextra;-Wpedantic;-fno-exceptions>"
  "$<$<CXX_COMPILER_FRONTEND_VARIANT:MSVC>:/W4;/EHs-;/EHc->"
)

add_test(NAME sched-flow.cpu.admission-model
  COMMAND sched-flow-cpu-admission-test model)
add_test(NAME sched-flow.cpu.admission-races
  COMMAND sched-flow-cpu-admission-test races)
set_tests_properties(sched-flow.cpu.admission-model sched-flow.cpu.admission-races
  PROPERTIES LABELS unit TIMEOUT 20)
