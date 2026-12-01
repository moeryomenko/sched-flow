function(add_signal_schedule_test name)
  find_program(SCHED_FLOW_TRY_OBJDUMP NAMES objdump REQUIRED)
  add_executable("${name}" "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/signal.cpp")
  target_link_libraries("${name}" PRIVATE sched_flow::try_schedule)
  set_target_properties("${name}" PROPERTIES
    CXX_EXTENSIONS OFF CXX_SCAN_FOR_MODULES OFF COMPILE_WARNING_AS_ERROR ON
  )
  target_compile_options("${name}" PRIVATE -Wall -Wextra -Wpedantic)
  add_test(NAME "${name}" COMMAND "${name}")
  add_test(NAME "${name}.audit"
    COMMAND "${CMAKE_COMMAND}" "-Dobjdump=${SCHED_FLOW_TRY_OBJDUMP}"
      "-Dartifact=$<TARGET_FILE:${name}>" -Daudit_handler=ON
      -P "${try_schedule_audit_script}"
  )
  set_tests_properties("${name}" "${name}.audit" PROPERTIES
    LABELS integration TIMEOUT 10)
endfunction()
