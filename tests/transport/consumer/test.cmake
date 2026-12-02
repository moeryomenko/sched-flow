find_program(transport_openssl openssl REQUIRED)

function(add_transport_test name target)
  set_target_properties(${target} PROPERTIES
    CXX_EXTENSIONS OFF CXX_SCAN_FOR_MODULES OFF COMPILE_WARNING_AS_ERROR ON)
  target_compile_options(${target} PRIVATE -Wall -Wextra -Wpedantic)
  add_test(NAME "${name}"
    COMMAND "${CMAKE_COMMAND}"
      "-Dopenssl=${transport_openssl}"
      "-Dtest=$<TARGET_FILE:${target}>"
      -P "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/fixture.cmake"
  )
  set_tests_properties("${name}" PROPERTIES LABELS integration TIMEOUT 30)
endfunction()
