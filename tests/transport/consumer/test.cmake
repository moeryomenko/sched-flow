find_program(transport_openssl openssl REQUIRED)
if(NOT TARGET OpenSSL::SSL)
  find_package(OpenSSL 3.0 REQUIRED COMPONENTS SSL)
endif()
if(NOT TARGET c-ares::cares)
  find_package(c-ares 1.34.9 REQUIRED CONFIG)
endif()

function(add_transport_test name target)
  target_sources(${target} PRIVATE "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/lifecycle.cpp")
  target_include_directories(${target} PRIVATE
    "$<TARGET_PROPERTY:OpenSSL::SSL,INTERFACE_INCLUDE_DIRECTORIES>"
    "$<TARGET_PROPERTY:c-ares::cares,INTERFACE_INCLUDE_DIRECTORIES>"
  )
  target_link_options(${target} PRIVATE
    "LINKER:--wrap=SSL_do_handshake" "LINKER:--wrap=SSL_free"
    "LINKER:--wrap=ares_getaddrinfo"
  )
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
