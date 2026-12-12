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

add_executable(sched-flow-cpu-grants-test grants.cpp)
target_link_libraries(sched-flow-cpu-grants-test PRIVATE
  sched-flow-cpu-admission Threads::Threads
)
set_target_properties(sched-flow-cpu-grants-test PROPERTIES
  CXX_EXTENSIONS OFF
  CXX_SCAN_FOR_MODULES OFF
  COMPILE_WARNING_AS_ERROR ON
)
target_compile_options(sched-flow-cpu-grants-test PRIVATE
  "$<$<CXX_COMPILER_FRONTEND_VARIANT:GNU>:-Wall;-Wextra;-Wpedantic;-fno-exceptions>"
  "$<$<CXX_COMPILER_FRONTEND_VARIANT:MSVC>:/W4;/EHs-;/EHc->"
)
add_test(NAME sched-flow.cpu.grants-model
  COMMAND sched-flow-cpu-grants-test model)
add_test(NAME sched-flow.cpu.grants-races
  COMMAND sched-flow-cpu-grants-test races)
set_tests_properties(sched-flow.cpu.grants-model sched-flow.cpu.grants-races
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
add_test(NAME sched-flow.cpu.grants-fabric
  COMMAND sched-flow-cpu-workers-test grants)
set_tests_properties(sched-flow.cpu.grants-fabric
  PROPERTIES LABELS integration TIMEOUT 20)

add_executable(sched-flow-cpu-arbitration-test arbitration.cpp)
target_include_directories(sched-flow-cpu-arbitration-test PRIVATE
  "${PROJECT_SOURCE_DIR}/src/cpu/workers"
  "${PROJECT_SOURCE_DIR}/src/cpu/admission"
  "${PROJECT_SOURCE_DIR}/src/control"
)
target_link_libraries(sched-flow-cpu-arbitration-test PRIVATE sched_flow::hosted)
set_target_properties(sched-flow-cpu-arbitration-test PROPERTIES
  CXX_EXTENSIONS OFF CXX_SCAN_FOR_MODULES OFF COMPILE_WARNING_AS_ERROR ON
)
target_compile_options(sched-flow-cpu-arbitration-test PRIVATE
  "$<$<CXX_COMPILER_FRONTEND_VARIANT:GNU>:-Wall;-Wextra;-Wpedantic>"
  "$<$<CXX_COMPILER_FRONTEND_VARIANT:MSVC>:/W4>"
)
add_test(NAME sched-flow.cpu.arbitration-differential
  COMMAND sched-flow-cpu-arbitration-test)
set_tests_properties(sched-flow.cpu.arbitration-differential
  PROPERTIES LABELS unit TIMEOUT 20)

add_executable(sched-flow-cpu-kernels-test kernels.cpp)
target_link_libraries(sched-flow-cpu-kernels-test PRIVATE sched_flow::hosted)
target_include_directories(sched-flow-cpu-kernels-test PRIVATE
  "${PROJECT_SOURCE_DIR}/src/cpu/kernels")
set_target_properties(sched-flow-cpu-kernels-test PROPERTIES
  CXX_EXTENSIONS OFF CXX_SCAN_FOR_MODULES OFF COMPILE_WARNING_AS_ERROR ON)
add_test(NAME sched-flow.cpu.kernels-policy
  COMMAND sched-flow-cpu-kernels-test policy)
add_test(NAME sched-flow.cpu.kernels-native
  COMMAND sched-flow-cpu-kernels-test native)
set_tests_properties(sched-flow.cpu.kernels-policy sched-flow.cpu.kernels-native
  PROPERTIES LABELS unit TIMEOUT 20)
set_tests_properties(sched-flow.cpu.kernels-native PROPERTIES SKIP_RETURN_CODE 77)
