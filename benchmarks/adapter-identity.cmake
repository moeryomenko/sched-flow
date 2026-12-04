# Only the named freeze build supplies the checked build binding. Normal
# standalone development builds keep their original commands and binaries.
function(sched_flow_bench_identity target)
  if(NOT DEFINED SCHED_FLOW_BENCH_BINDING)
    return()
  endif()
  string(LENGTH "${SCHED_FLOW_BENCH_BINDING}" binding_size)
  if(NOT binding_size EQUAL 64 OR
     NOT SCHED_FLOW_BENCH_BINDING MATCHES "^[0-9a-f]+$" OR
     NOT CMAKE_SYSTEM_NAME STREQUAL "Linux" OR
     NOT CMAKE_SYSTEM_PROCESSOR STREQUAL "x86_64" OR
     NOT CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
    message(FATAL_ERROR "Invalid Linux GCC benchmark build binding")
  endif()
  set(adapter_role "${target}")
  configure_file("${CMAKE_CURRENT_FUNCTION_LIST_DIR}/adapter-identity.cpp.in"
                 "${CMAKE_CURRENT_BINARY_DIR}/adapter-identity-${target}.cpp" @ONLY)
  target_sources("${target}" PRIVATE
                 "${CMAKE_CURRENT_BINARY_DIR}/adapter-identity-${target}.cpp")
endfunction()
