option(SCHED_FLOW_TEST_NAMED_URING "Require the A3 named Linux io_uring tests" OFF)
include(UringBaseline.cmake)
if(TARGET sched-flow-linux-uring)
  configure_file(io/baseline.hpp.in "${PROJECT_BINARY_DIR}/tests/uring-fixture/baseline.hpp" @ONLY)
endif()
if(SCHED_FLOW_TEST_NAMED_URING AND
   (NOT TARGET sched-flow-runtime OR NOT SCHED_FLOW_LIBURING_VERSION STREQUAL uring_baseline_liburing OR
    NOT CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|amd64|AMD64)$"))
  message(FATAL_ERROR "The named io_uring tests require the Linux x86-64 runtime and liburing ${uring_baseline_liburing}.")
endif()
if(SCHED_FLOW_TEST_NAMED_URING)
  require_named_uring("${SCHED_FLOW_LIBURING_VERSION}")
endif()

add_subdirectory(stop)
add_subdirectory(execution)
add_subdirectory(control)
add_subdirectory(hosted)
include(consumer/queue.cmake)
add_queue_tests(sched-flow "${CMAKE_CURRENT_SOURCE_DIR}/consumer")
set(try_schedule_audit_script "${PROJECT_SOURCE_DIR}/src/try_schedule/audit.cmake")
if(SCHED_FLOW_ENABLE_TRY_SCHEDULE)
  add_subdirectory(try_schedule)
endif()

add_executable(sched-flow-erased-test consumer/erased.cpp consumer/erased-allocation.cpp)
target_link_libraries(sched-flow-erased-test PRIVATE sched_flow::core)
set_target_properties(sched-flow-erased-test PROPERTIES
  CXX_EXTENSIONS OFF CXX_SCAN_FOR_MODULES OFF COMPILE_WARNING_AS_ERROR ON)
target_compile_options(sched-flow-erased-test PRIVATE
  "$<$<CXX_COMPILER_FRONTEND_VARIANT:GNU>:-Wall;-Wextra;-Wpedantic>"
  "$<$<CXX_COMPILER_FRONTEND_VARIANT:MSVC>:/W4>"
)
add_test(NAME sched-flow.erased COMMAND sched-flow-erased-test)
set_tests_properties(sched-flow.erased PROPERTIES LABELS unit TIMEOUT 10)

add_executable(sched-flow-cleanup-test consumer/cleanup.cpp consumer/erased-allocation.cpp)
target_link_libraries(sched-flow-cleanup-test PRIVATE sched_flow::extensions)
set_target_properties(sched-flow-cleanup-test PROPERTIES
  CXX_EXTENSIONS OFF CXX_SCAN_FOR_MODULES OFF COMPILE_WARNING_AS_ERROR ON)
target_compile_options(sched-flow-cleanup-test PRIVATE
  "$<$<CXX_COMPILER_FRONTEND_VARIANT:GNU>:-Wall;-Wextra;-Wpedantic>"
  "$<$<CXX_COMPILER_FRONTEND_VARIANT:MSVC>:/W4>"
)
add_test(NAME sched-flow.cleanup COMMAND sched-flow-cleanup-test)
set_tests_properties(sched-flow.cleanup PROPERTIES LABELS unit TIMEOUT 10)

add_executable(sched-flow-version-test)
target_sources(sched-flow-version-test PRIVATE consumer/main.cpp)
target_link_libraries(sched-flow-version-test PRIVATE sched_flow::core)
set_target_properties(sched-flow-version-test PROPERTIES
  CXX_EXTENSIONS OFF
  CXX_SCAN_FOR_MODULES OFF
  COMPILE_WARNING_AS_ERROR ON
)
target_compile_options(sched-flow-version-test PRIVATE
  "$<$<CXX_COMPILER_FRONTEND_VARIANT:GNU>:-Wall;-Wextra;-Wpedantic>"
  "$<$<CXX_COMPILER_FRONTEND_VARIANT:MSVC>:/W4>"
)

add_test(NAME sched-flow.version COMMAND sched-flow-version-test)
set_tests_properties(sched-flow.version PROPERTIES LABELS unit TIMEOUT 10)

get_property(consumer_multi_config GLOBAL PROPERTY GENERATOR_IS_MULTI_CONFIG)
add_test(NAME sched-flow.installed-consumer
  COMMAND "${CMAKE_COMMAND}"
    "-Dproducer_build=${PROJECT_BINARY_DIR}"
    "-Dproducer_libdir=${CMAKE_INSTALL_LIBDIR}"
    "-Dconsumer_source=${CMAKE_CURRENT_SOURCE_DIR}/consumer"
    "-Dhosted_test_source=${CMAKE_CURRENT_SOURCE_DIR}/hosted/hosted.cpp"
    "-Dhosted_example_source=${PROJECT_SOURCE_DIR}/examples/hosted.cpp"
    "-Dtry_schedule_test_source=${CMAKE_CURRENT_SOURCE_DIR}/try_schedule"
    "-Dtry_schedule_audit_script=${try_schedule_audit_script}"
    "-Dexpect_try_schedule=${SCHED_FLOW_ENABLE_TRY_SCHEDULE}"
    "-Dexpect_bulk=${SCHED_FLOW_ENABLE_BULK}"
    "-Dtest_root=${CMAKE_CURRENT_BINARY_DIR}"
    "-Dgenerator=${CMAKE_GENERATOR}"
    "-Dgenerator_platform=${CMAKE_GENERATOR_PLATFORM}"
    "-Dgenerator_toolset=${CMAKE_GENERATOR_TOOLSET}"
    "-Dmulti_config=${consumer_multi_config}"
    "-Dcompiler=${CMAKE_CXX_COMPILER}"
    "-Dconfig=$<CONFIG>"
    "-Dctest=${CMAKE_CTEST_COMMAND}"
    -P "${CMAKE_CURRENT_SOURCE_DIR}/installed-consumer.cmake"
)
set_tests_properties(sched-flow.installed-consumer PROPERTIES LABELS consumer TIMEOUT 180)

if(CMAKE_SYSTEM_NAME STREQUAL "Linux" AND CMAKE_SIZEOF_VOID_P EQUAL 8 AND
   CMAKE_CXX_COMPILER_FRONTEND_VARIANT STREQUAL "GNU" AND NOT CMAKE_CROSSCOMPILING)
  include(CheckCXXSymbolExists)
  check_cxx_symbol_exists(__GLIBC__ "features.h" static_audit_glibc)
  if(static_audit_glibc)
    add_test(NAME sched-flow.static-installed-consumer
      COMMAND "${CMAKE_COMMAND}"
        "-Dproducer_build=${PROJECT_BINARY_DIR}"
        "-Dproducer_libdir=${CMAKE_INSTALL_LIBDIR}"
        "-Dconsumer_source=${CMAKE_CURRENT_SOURCE_DIR}/static"
        "-Dtest_root=${CMAKE_CURRENT_BINARY_DIR}"
        "-Dgenerator=${CMAKE_GENERATOR}"
        "-Dgenerator_platform=${CMAKE_GENERATOR_PLATFORM}"
        "-Dgenerator_toolset=${CMAKE_GENERATOR_TOOLSET}"
        "-Dmulti_config=${consumer_multi_config}"
        "-Dcompiler=${CMAKE_CXX_COMPILER}"
        "-Dconfig=$<CONFIG>"
        "-Dctest=${CMAKE_CTEST_COMMAND}"
        "-Dexpect_runtime=$<TARGET_EXISTS:sched-flow-runtime>"
        "-Dconsumer_named_uring=${SCHED_FLOW_TEST_NAMED_URING}"
        -Dconsumer_parallel=2
        -Dconsumer_verbose=ON
        -P "${CMAKE_CURRENT_SOURCE_DIR}/installed-consumer.cmake")
    set_tests_properties(sched-flow.static-installed-consumer PROPERTIES
      LABELS "consumer;static" TIMEOUT 120)
  endif()
endif()
if(SCHED_FLOW_TEST_NAMED_URING)
  if(NOT TEST sched-flow.static-installed-consumer)
    message(FATAL_ERROR "The named io_uring tests require the installed STATIC audit.")
  endif()
  set_property(TEST sched-flow.static-installed-consumer APPEND PROPERTY LABELS named-uring)
endif()

if(CMAKE_GENERATOR MATCHES "^Ninja" AND
   CMAKE_CXX_COMPILER_ID MATCHES "^(GNU|Clang|AppleClang)$" AND
   CMAKE_CXX_COMPILER_FRONTEND_VARIANT STREQUAL "GNU" AND NOT CMAKE_CROSSCOMPILING)
  add_test(NAME sched-flow.package-configurations
    COMMAND "${CMAKE_COMMAND}"
      "-Dproject_source=${PROJECT_SOURCE_DIR}"
      "-Dtest_root=${CMAKE_CURRENT_BINARY_DIR}"
      "-Dcompiler=${CMAKE_CXX_COMPILER}"
      "-Dctest=${CMAKE_CTEST_COMMAND}"
      -P "${CMAKE_CURRENT_SOURCE_DIR}/package-configurations.cmake"
  )
  set_tests_properties(sched-flow.package-configurations
    PROPERTIES LABELS consumer TIMEOUT 180
  )
endif()

add_subdirectory(memory)
add_subdirectory(flow)
add_subdirectory(cpu)
add_subdirectory(io)
if(TARGET sched-flow-linux-net)
  add_subdirectory(net)
endif()
if(TARGET sched-flow-runtime)
  add_subdirectory(runtime)
endif()
if(TARGET sched-flow-transport)
  add_subdirectory(transport)
endif()
if(TARGET sched-flow-compiler)
  add_subdirectory(compiler)
endif()
