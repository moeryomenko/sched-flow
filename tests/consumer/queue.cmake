function(add_queue_tests prefix source_dir)
  set(queue_target "${prefix}-queue")
  set(static_target "${prefix}-static-queue")
  add_executable("${queue_target}" "${source_dir}/queue.cpp")
  add_executable("${static_target}" "${source_dir}/static-queue.cpp"
                                    "${source_dir}/erased-allocation.cpp")
  foreach(target IN ITEMS "${queue_target}" "${static_target}")
    target_link_libraries("${target}" PRIVATE sched_flow::extensions)
    set_target_properties("${target}" PROPERTIES CXX_EXTENSIONS OFF
      CXX_SCAN_FOR_MODULES OFF COMPILE_WARNING_AS_ERROR ON)
    target_compile_options("${target}" PRIVATE
      "$<$<CXX_COMPILER_FRONTEND_VARIANT:GNU>:-Wall;-Wextra;-Wpedantic>"
      "$<$<CXX_COMPILER_FRONTEND_VARIANT:MSVC>:/W4>"
    )
    add_test(NAME "${target}" COMMAND "${target}")
    set_tests_properties("${target}" PROPERTIES LABELS unit TIMEOUT 20)
  endforeach()
  target_compile_definitions("${static_target}" PRIVATE TEST_WITHOUT_EXCEPTIONS)
  target_compile_options("${static_target}" PRIVATE
    "$<$<CXX_COMPILER_FRONTEND_VARIANT:GNU>:-fno-exceptions>"
    "$<$<CXX_COMPILER_FRONTEND_VARIANT:MSVC>:/EHs-;/EHc->"
  )
endfunction()
