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

add_executable(sched-flow-cpu-workers-test workers.cpp)
target_include_directories(sched-flow-cpu-workers-test PRIVATE
  "${PROJECT_SOURCE_DIR}/src/cpu/workers"
  "${PROJECT_SOURCE_DIR}/src/cpu/admission"
  "${PROJECT_SOURCE_DIR}/src/control"
)
target_link_libraries(sched-flow-cpu-workers-test PRIVATE sched_flow::hosted)
set_target_properties(sched-flow-cpu-workers-test PROPERTIES
  CXX_EXTENSIONS OFF
  CXX_SCAN_FOR_MODULES OFF
  COMPILE_WARNING_AS_ERROR ON
)
target_compile_options(sched-flow-cpu-workers-test PRIVATE
  "$<$<CXX_COMPILER_FRONTEND_VARIANT:GNU>:-Wall;-Wextra;-Wpedantic>"
  "$<$<CXX_COMPILER_FRONTEND_VARIANT:MSVC>:/W4>"
)
add_test(NAME sched-flow.cpu.workers COMMAND sched-flow-cpu-workers-test)
set_tests_properties(sched-flow.cpu.workers PROPERTIES LABELS unit TIMEOUT 20)
