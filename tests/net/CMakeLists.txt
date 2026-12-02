add_executable(sched-flow-net-test sockets.cpp)
target_link_libraries(sched-flow-net-test PRIVATE sched-flow-linux-net)
target_link_options(sched-flow-net-test PRIVATE
  "LINKER:--wrap=getsockname" "LINKER:--wrap=close" "LINKER:--wrap=io_uring_submit"
  "LINKER:--wrap=io_uring_peek_batch_cqe"
)
if(TARGET sched_flow::linux_uring)
  get_target_property(net_zcrx_interface sched-flow-linux-uring SCHED_FLOW_URING_HAS_ZCRX)
  if(net_zcrx_interface)
    add_executable(sched-flow-net-hardware-receive-test hardware_receive.cpp)
    target_link_libraries(sched-flow-net-hardware-receive-test PRIVATE
      sched_flow::linux_uring PkgConfig::SchedFlowLiburing)
    set_target_properties(sched-flow-net-hardware-receive-test PROPERTIES
      CXX_EXTENSIONS OFF CXX_SCAN_FOR_MODULES OFF COMPILE_WARNING_AS_ERROR ON)
    target_compile_options(sched-flow-net-hardware-receive-test PRIVATE -Wall -Wextra -Wpedantic)
    foreach(call IN ITEMS uname getsockopt getpeername ioctl close munmap
        io_uring_queue_init_params io_uring_queue_exit io_uring_register_probe
        io_uring_register_ifq io_uring_submit io_uring_get_events)
      target_link_options(sched-flow-net-hardware-receive-test PRIVATE "LINKER:--wrap=${call}")
    endforeach()
    add_test(NAME sched-flow.net-hardware-receive-model COMMAND sched-flow-net-hardware-receive-test)
    set_tests_properties(sched-flow.net-hardware-receive-model PROPERTIES LABELS unit TIMEOUT 20)
  endif()
  add_executable(sched-flow-net-direct-test direct_accept.cpp)
  target_include_directories(sched-flow-net-direct-test PRIVATE
    "${PROJECT_SOURCE_DIR}/src/io/uring")
  target_link_libraries(sched-flow-net-direct-test PRIVATE
    sched_flow::linux_uring PkgConfig::SchedFlowLiburing)
  set_target_properties(sched-flow-net-direct-test PROPERTIES
    CXX_EXTENSIONS OFF CXX_SCAN_FOR_MODULES OFF COMPILE_WARNING_AS_ERROR ON)
  target_compile_options(sched-flow-net-direct-test PRIVATE -Wall -Wextra -Wpedantic)
  add_test(NAME sched-flow.net-direct-model COMMAND sched-flow-net-direct-test)
  set_tests_properties(sched-flow.net-direct-model PROPERTIES LABELS unit TIMEOUT 5)
  if(SCHED_FLOW_TEST_NAMED_URING)
    add_test(NAME sched-flow.net-direct-named
      COMMAND sched-flow-net-public-test direct "${uring_baseline_release}" "${uring_baseline_build}")
    set_tests_properties(sched-flow.net-direct-named PROPERTIES LABELS named-uring TIMEOUT 20)
  endif()

  target_include_directories(sched-flow-net-test PRIVATE
    "${PROJECT_SOURCE_DIR}/src/net"
    "${PROJECT_SOURCE_DIR}/src/io/uring"
  )
  target_link_libraries(sched-flow-net-test PRIVATE
    PkgConfig::SchedFlowLiburing
    sched-flow-operation-control
  )
endif()
set_target_properties(sched-flow-net-test PROPERTIES
  CXX_EXTENSIONS OFF
  CXX_SCAN_FOR_MODULES OFF
  COMPILE_WARNING_AS_ERROR ON
)
target_compile_options(sched-flow-net-test PRIVATE -Wall -Wextra -Wpedantic)
add_test(NAME sched-flow.net-sockets COMMAND sched-flow-net-test)
add_test(NAME sched-flow.net-zero-copy-send COMMAND sched-flow-net-test zero-copy)
set_tests_properties(sched-flow.net-sockets sched-flow.net-zero-copy-send
  PROPERTIES LABELS integration TIMEOUT 20)
set_tests_properties(sched-flow.net-zero-copy-send PROPERTIES SKIP_RETURN_CODE 77)
if(SCHED_FLOW_TEST_NAMED_URING)
  add_test(NAME sched-flow.net-bundle-cq-budget
    COMMAND sched-flow-net-test bundle-cq-budget
      "${uring_baseline_release}" "${uring_baseline_build}")
  set_tests_properties(sched-flow.net-bundle-cq-budget PROPERTIES
    LABELS "integration;named-uring" TIMEOUT 20)
endif()

add_executable(sched-flow-net-public-test consumer/main.cpp)
target_link_libraries(sched-flow-net-public-test PRIVATE sched-flow-linux-net)
target_compile_definitions(sched-flow-net-public-test
  PRIVATE SCHED_FLOW_TEST_BUNDLE_EVENTS)
target_link_libraries(sched-flow-net-public-test PRIVATE PkgConfig::SchedFlowLiburing)
target_link_options(sched-flow-net-public-test PRIVATE
  "LINKER:--wrap=io_uring_submit" "LINKER:--wrap=io_uring_peek_batch_cqe"
  "LINKER:--wrap=io_uring_free_buf_ring"
)
set_target_properties(sched-flow-net-public-test PROPERTIES
  CXX_EXTENSIONS OFF
  CXX_SCAN_FOR_MODULES OFF
  COMPILE_WARNING_AS_ERROR ON
)
target_compile_options(sched-flow-net-public-test PRIVATE -Wall -Wextra -Wpedantic)
add_test(NAME sched-flow.net-public COMMAND sched-flow-net-public-test)
add_test(NAME sched-flow.net-bundle COMMAND sched-flow-net-public-test bundle)
set_tests_properties(sched-flow.net-public PROPERTIES LABELS integration TIMEOUT 20)
foreach(profile IN ITEMS multishot incremental)
  add_test(NAME sched-flow.net-public-${profile}
    COMMAND sched-flow-net-public-test ${profile})
  set_tests_properties(sched-flow.net-public-${profile}
    PROPERTIES LABELS integration TIMEOUT 20 SKIP_RETURN_CODE 77)
endforeach()
set_tests_properties(sched-flow.net-bundle
  PROPERTIES LABELS integration TIMEOUT 20 SKIP_RETURN_CODE 77)

if(TARGET sched_flow::linux_uring)
  add_executable(sched-flow-net-receive-test receive_native.cpp)
  target_include_directories(sched-flow-net-receive-test PRIVATE
    "${PROJECT_SOURCE_DIR}/src/io/uring" "${PROJECT_BINARY_DIR}/tests/uring-fixture")
  target_link_libraries(sched-flow-net-receive-test PRIVATE
    sched_flow::linux_uring PkgConfig::SchedFlowLiburing)
  set_target_properties(sched-flow-net-receive-test PROPERTIES
    CXX_EXTENSIONS OFF CXX_SCAN_FOR_MODULES OFF COMPILE_WARNING_AS_ERROR ON)
  target_compile_options(sched-flow-net-receive-test PRIVATE -Wall -Wextra -Wpedantic)
  add_test(NAME sched-flow.net-receive-model COMMAND sched-flow-net-receive-test model)
  set_tests_properties(sched-flow.net-receive-model PROPERTIES LABELS unit TIMEOUT 5)
  foreach(profile IN ITEMS multishot incremental)
    add_test(NAME sched-flow.net-receive-native-${profile}
      COMMAND sched-flow-net-receive-test ${profile})
    set_tests_properties(sched-flow.net-receive-native-${profile}
      PROPERTIES LABELS integration TIMEOUT 12 SKIP_RETURN_CODE 77)
  endforeach()

  get_property(net_consumer_multi_config GLOBAL PROPERTY GENERATOR_IS_MULTI_CONFIG)
  add_test(NAME sched-flow.net-installed-consumer
    COMMAND "${CMAKE_COMMAND}"
      "-Dproducer_build=${PROJECT_BINARY_DIR}"
      "-Dproducer_libdir=${CMAKE_INSTALL_LIBDIR}"
      "-Dconsumer_named_uring=${SCHED_FLOW_TEST_NAMED_URING}"
      -Dconsumer_verbose=ON
      -Dconsumer_parallel=2
      "-Dconsumer_source=${CMAKE_CURRENT_SOURCE_DIR}/consumer"
      "-Dtest_root=${CMAKE_CURRENT_BINARY_DIR}"
      "-Dgenerator=${CMAKE_GENERATOR}"
      "-Dgenerator_platform=${CMAKE_GENERATOR_PLATFORM}"
      "-Dgenerator_toolset=${CMAKE_GENERATOR_TOOLSET}"
      "-Dmulti_config=${net_consumer_multi_config}"
      "-Dcompiler=${CMAKE_CXX_COMPILER}"
      "-Dconfig=$<CONFIG>"
      "-Dctest=${CMAKE_CTEST_COMMAND}"
      -P "${CMAKE_CURRENT_SOURCE_DIR}/../installed-consumer.cmake"
  )
  set_tests_properties(sched-flow.net-installed-consumer PROPERTIES LABELS consumer TIMEOUT 180)
  if(SCHED_FLOW_TEST_NAMED_URING)
    set_property(TEST sched-flow.net-installed-consumer APPEND PROPERTY LABELS named-uring)
  endif()
endif()
