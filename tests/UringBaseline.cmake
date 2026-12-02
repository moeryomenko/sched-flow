# Test-only provisioning for the named A3/A4 qualification runs.
set(uring_baseline_machine "x86_64")
set(uring_baseline_release "7.3.6-arch1-2")
set(uring_baseline_build "#1 SMP PREEMPT_DYNAMIC Sat, 28 Nov 2026 21:15:57 +0000")
set(uring_baseline_liburing "2.15")
string(REPLACE "." ";" uring_baseline_version "${uring_baseline_liburing}")
list(GET uring_baseline_version 0 uring_baseline_major)
list(GET uring_baseline_version 1 uring_baseline_minor)

function(require_named_uring liburing)
  execute_process(COMMAND uname -m OUTPUT_VARIABLE machine
    OUTPUT_STRIP_TRAILING_WHITESPACE COMMAND_ERROR_IS_FATAL ANY)
  execute_process(COMMAND uname -r OUTPUT_VARIABLE release
    OUTPUT_STRIP_TRAILING_WHITESPACE COMMAND_ERROR_IS_FATAL ANY)
  execute_process(COMMAND uname -v OUTPUT_VARIABLE build
    OUTPUT_STRIP_TRAILING_WHITESPACE COMMAND_ERROR_IS_FATAL ANY)
  if(NOT machine STREQUAL uring_baseline_machine OR
     NOT release STREQUAL uring_baseline_release OR
     NOT build STREQUAL uring_baseline_build OR
     NOT liburing STREQUAL uring_baseline_liburing)
    message(FATAL_ERROR "Named io_uring tests require the A3 kernel and liburing tuple.")
  endif()
endfunction()
