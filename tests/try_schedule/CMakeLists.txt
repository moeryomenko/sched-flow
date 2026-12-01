include(signal-test.cmake)
add_signal_schedule_test(sched-flow.try-schedule)

if(CMAKE_GENERATOR STREQUAL "Ninja")
  foreach(case IN ITEMS install-config option-transition failed-audit)
    add_test(NAME "sched-flow.try-schedule.${case}"
      COMMAND "${CMAKE_COMMAND}"
        "-Dcase=${case}" "-Dsource=${PROJECT_SOURCE_DIR}"
        "-Dcompiler=${CMAKE_CXX_COMPILER}" "-Dwork_root=${CMAKE_CURRENT_BINARY_DIR}"
        "-Dproducer_build=${PROJECT_BINARY_DIR}" "-Dobjdump=${SCHED_FLOW_TRY_OBJDUMP}"
        "-Daudit_script=${try_schedule_audit_script}"
        -P "${CMAKE_CURRENT_SOURCE_DIR}/package-regressions.cmake"
    )
    set_tests_properties("sched-flow.try-schedule.${case}" PROPERTIES LABELS consumer TIMEOUT 180)
  endforeach()
endif()
