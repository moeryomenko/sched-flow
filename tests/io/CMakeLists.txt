add_executable(sched-flow-io-test consumer/main.cpp)
target_link_libraries(sched-flow-io-test PRIVATE sched_flow::io)
add_test(NAME sched-flow.io-values COMMAND sched-flow-io-test)
set_tests_properties(sched-flow.io-values PROPERTIES LABELS unit TIMEOUT 20)
set(io_test_targets sched-flow-io-test)

find_package(Threads REQUIRED)
add_executable(sched-flow-uring-cycle-test uring_cycle.cpp)
target_link_libraries(sched-flow-uring-cycle-test PRIVATE sched_flow::core Threads::Threads)
target_include_directories(sched-flow-uring-cycle-test PRIVATE "${PROJECT_SOURCE_DIR}/src/io/uring")
add_test(NAME sched-flow.uring-cycle COMMAND sched-flow-uring-cycle-test)
set_tests_properties(sched-flow.uring-cycle PROPERTIES LABELS unit TIMEOUT 20)
list(APPEND io_test_targets sched-flow-uring-cycle-test)

if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
  add_executable(sched-flow-native-endpoint-test native_endpoint.cpp)
  target_link_libraries(sched-flow-native-endpoint-test PRIVATE sched_flow::io)
  target_include_directories(sched-flow-native-endpoint-test PRIVATE "${PROJECT_SOURCE_DIR}/src/io")
  add_test(NAME sched-flow.native-endpoint COMMAND sched-flow-native-endpoint-test)
  set_tests_properties(sched-flow.native-endpoint PROPERTIES LABELS unit TIMEOUT 20)
  list(APPEND io_test_targets sched-flow-native-endpoint-test)
endif()

if(TARGET sched-flow-linux-uring)
  add_executable(sched-flow-uring-bundle-test uring_bundle.cpp)
  target_link_libraries(sched-flow-uring-bundle-test PRIVATE sched-flow-linux-uring)
  add_test(NAME sched-flow.uring-bundle-model COMMAND sched-flow-uring-bundle-test)
  set_tests_properties(sched-flow.uring-bundle-model PROPERTIES LABELS unit TIMEOUT 20)
  list(APPEND io_test_targets sched-flow-uring-bundle-test)
  if(SCHED_FLOW_TEST_NAMED_URING)
    add_executable(sched-flow-uring-bundle-native-test uring_bundle_native.cpp)
    target_include_directories(sched-flow-uring-bundle-native-test PRIVATE
      "${PROJECT_SOURCE_DIR}/src/io/uring" "${PROJECT_BINARY_DIR}/tests/uring-fixture")
    target_link_libraries(sched-flow-uring-bundle-native-test PRIVATE
      sched-flow-linux-uring PkgConfig::SchedFlowLiburing sched-flow-operation-control)
    add_test(NAME sched-flow.uring-bundle-native
      COMMAND sched-flow-uring-bundle-native-test)
    set_tests_properties(sched-flow.uring-bundle-native
      PROPERTIES LABELS "integration;named-uring" TIMEOUT 12)
    list(APPEND io_test_targets sched-flow-uring-bundle-native-test)
  endif()
  add_executable(sched-flow-uring-nic-support-test consumer/uring_nic.cpp)
  target_link_libraries(sched-flow-uring-nic-support-test PRIVATE sched-flow-linux-uring)
  get_target_property(zcrx_interface sched-flow-linux-uring SCHED_FLOW_URING_HAS_ZCRX)
  add_test(NAME sched-flow.uring-nic-support
    COMMAND sched-flow-uring-nic-support-test "$<IF:$<BOOL:${zcrx_interface}>,ON,OFF>")
  set_tests_properties(sched-flow.uring-nic-support PROPERTIES LABELS unit TIMEOUT 20)
  list(APPEND io_test_targets sched-flow-uring-nic-support-test)
  if(zcrx_interface)
    add_executable(sched-flow-uring-nic-model-test uring_nic.cpp)
    target_link_libraries(sched-flow-uring-nic-model-test PRIVATE sched-flow-linux-uring
                          PkgConfig::SchedFlowLiburing)
    target_include_directories(sched-flow-uring-nic-model-test PRIVATE
      "${PROJECT_SOURCE_DIR}/src/io/uring")
    target_link_options(sched-flow-uring-nic-model-test PRIVATE
      "LINKER:--wrap=io_uring_register_ifq")
    add_test(NAME sched-flow.uring-nic-model COMMAND sched-flow-uring-nic-model-test)
    set_tests_properties(sched-flow.uring-nic-model PROPERTIES LABELS unit TIMEOUT 20)
    list(APPEND io_test_targets sched-flow-uring-nic-model-test)
  endif()
  add_executable(sched-flow-uring-send-test uring_send.cpp)
  target_link_libraries(sched-flow-uring-send-test PRIVATE sched-flow-linux-uring)
  add_test(NAME sched-flow.uring-send-model COMMAND sched-flow-uring-send-test)
  set_tests_properties(sched-flow.uring-send-model PROPERTIES LABELS unit TIMEOUT 20)
  list(APPEND io_test_targets sched-flow-uring-send-test)
  add_executable(sched-flow-uring-device-test uring_device.cpp)
  target_include_directories(sched-flow-uring-device-test PRIVATE
    "${PROJECT_SOURCE_DIR}/src/io/uring")
  target_link_libraries(sched-flow-uring-device-test PRIVATE sched-flow-linux-uring)
  add_test(NAME sched-flow.uring-device COMMAND sched-flow-uring-device-test)
  set_tests_properties(sched-flow.uring-device PROPERTIES LABELS unit TIMEOUT 20)
  list(APPEND io_test_targets sched-flow-uring-device-test)
  if(SCHED_FLOW_LIBURING_VERSION STREQUAL uring_baseline_liburing)
    # Built here; run only inside the private guest with its disposable disk.
    add_executable(sched-flow-uring-device-guest iopoll-vm/device.cpp)
    target_include_directories(sched-flow-uring-device-guest PRIVATE
      "${PROJECT_SOURCE_DIR}/src/io/uring" "${PROJECT_BINARY_DIR}/tests/uring-fixture")
    target_link_libraries(sched-flow-uring-device-guest PRIVATE
      sched-flow-linux-uring PkgConfig::SchedFlowLiburing
      sched-flow-operation-control Threads::Threads)
    target_link_options(sched-flow-uring-device-guest PRIVATE
      "LINKER:--wrap=io_uring_submit" "LINKER:--wrap=io_uring_peek_batch_cqe")
    list(APPEND io_test_targets sched-flow-uring-device-guest)
  endif()

  add_executable(sched-flow-uring-retirement-test uring_retirement.cpp)
  target_link_libraries(sched-flow-uring-retirement-test PRIVATE sched-flow-linux-uring)
  target_link_options(sched-flow-uring-retirement-test PRIVATE
    "LINKER:--wrap=io_uring_register_files_sparse"
    "LINKER:--wrap=io_uring_register_buffers_sparse"
    "LINKER:--wrap=io_uring_register_files_update_tag"
    "LINKER:--wrap=io_uring_register_buffers_update_tag"
    "LINKER:--wrap=io_uring_unregister_files"
    "LINKER:--wrap=io_uring_unregister_buffers"
    "LINKER:--wrap=io_uring_clone_buffers"
  )
  add_test(NAME sched-flow.uring-retirement COMMAND sched-flow-uring-retirement-test)
  add_test(NAME sched-flow.uring-file-admission
    COMMAND sched-flow-uring-retirement-test file-admission)
  set_tests_properties(sched-flow.uring-retirement sched-flow.uring-file-admission
    PROPERTIES LABELS unit TIMEOUT 20)
  list(APPEND io_test_targets sched-flow-uring-retirement-test)
  add_executable(sched-flow-uring-native-test uring_native.cpp)
  target_link_libraries(sched-flow-uring-native-test PRIVATE sched-flow-linux-uring Threads::Threads)
  target_link_options(sched-flow-uring-native-test PRIVATE
    "LINKER:--wrap=io_uring_queue_init_params"
    "LINKER:--wrap=io_uring_submit"
    "LINKER:--wrap=io_uring_minor_version"
    "LINKER:--wrap=uname"
  )
  add_test(NAME sched-flow.uring-provisioning
    COMMAND sched-flow-uring-native-test provisioning)
  add_test(NAME sched-flow.uring-native COMMAND sched-flow-uring-native-test local)
  add_test(NAME sched-flow.uring-fixed COMMAND sched-flow-uring-native-test fixed-local)
  set_tests_properties(sched-flow.uring-provisioning sched-flow.uring-native sched-flow.uring-fixed
    PROPERTIES LABELS integration TIMEOUT 20)
  if(SCHED_FLOW_TEST_NAMED_URING)
    add_executable(sched-flow-uring-clone-test consumer/files.cpp)
    target_link_libraries(sched-flow-uring-clone-test PRIVATE
      sched-flow-linux-uring PkgConfig::SchedFlowLiburing)
    target_link_options(sched-flow-uring-clone-test PRIVATE "LINKER:--wrap=io_uring_submit")
    add_test(NAME sched-flow.uring-clone-named
      COMMAND sched-flow-uring-clone-test clone-pinned "${uring_baseline_release}" "${uring_baseline_build}")
    set_tests_properties(sched-flow.uring-clone-named PROPERTIES LABELS named-uring TIMEOUT 20)
    list(APPEND io_test_targets sched-flow-uring-clone-test)
    add_test(NAME sched-flow.uring-named
      COMMAND sched-flow-uring-native-test pinned "${uring_baseline_release}" "${uring_baseline_build}")
    set_tests_properties(sched-flow.uring-named PROPERTIES LABELS named-uring TIMEOUT 20)
    add_test(NAME sched-flow.uring-fixed-named
      COMMAND sched-flow-uring-native-test fixed-pinned "${uring_baseline_release}" "${uring_baseline_build}")
    set_tests_properties(sched-flow.uring-fixed-named PROPERTIES LABELS named-uring TIMEOUT 20)
  endif()
  list(APPEND io_test_targets sched-flow-uring-native-test)
  add_executable(sched-flow-files-test files.cpp)
  target_link_libraries(sched-flow-files-test PRIVATE sched-flow-linux-uring)
  target_link_options(sched-flow-files-test PRIVATE
    "LINKER:--wrap=io_uring_submit"
    "LINKER:--wrap=io_uring_wait_cqe_timeout"
    "LINKER:--wrap=io_uring_wait_cqes_min_timeout"
  )
  target_link_libraries(sched-flow-files-test PRIVATE Threads::Threads)
  add_test(NAME sched-flow.files-native COMMAND sched-flow-files-test local)
  add_test(NAME sched-flow.uring-poll-config COMMAND sched-flow-files-test poll-config)
  set_tests_properties(sched-flow.files-native sched-flow.uring-poll-config
    PROPERTIES LABELS integration TIMEOUT 20)
  add_executable(sched-flow-file-delivery-test consumer/file_delivery.cpp)
  target_link_libraries(sched-flow-file-delivery-test PRIVATE
    sched_flow::linux_uring sched_flow::extensions sched_flow::hosted)
  add_test(NAME sched-flow.file-delivery-native COMMAND sched-flow-file-delivery-test)
  set_tests_properties(sched-flow.file-delivery-native PROPERTIES LABELS integration TIMEOUT 20)
  list(APPEND io_test_targets sched-flow-file-delivery-test)
  if(SCHED_FLOW_TEST_NAMED_URING)
    add_executable(sched-flow-uring-batch-test uring_batch.cpp)
    # Compile the park-boundary latches only into this fixture.
    target_sources(sched-flow-uring-batch-test PRIVATE
      "${PROJECT_SOURCE_DIR}/src/io/uring/poll/batch_issuer.cpp"
      "${PROJECT_SOURCE_DIR}/src/io/uring/ring.cpp")
    target_compile_definitions(sched-flow-uring-batch-test PRIVATE
      SCHED_FLOW_TEST_BATCH_SELECTION
      "SCHED_FLOW_URING_MAJOR=${uring_baseline_major}"
      "SCHED_FLOW_URING_MINOR=${uring_baseline_minor}")
    target_include_directories(sched-flow-uring-batch-test PRIVATE
      "${PROJECT_SOURCE_DIR}/src/io/uring" "${PROJECT_BINARY_DIR}/tests/uring-fixture")
    target_link_libraries(sched-flow-uring-batch-test PRIVATE
      sched-flow-linux-uring PkgConfig::SchedFlowLiburing
      sched-flow-operation-control Threads::Threads)
    target_link_options(sched-flow-uring-batch-test PRIVATE
      "LINKER:--wrap=io_uring_submit"
      "LINKER:--wrap=io_uring_queue_init_params"
      "LINKER:--wrap=io_uring_queue_exit"
      "LINKER:--wrap=io_uring_get_events"
      "LINKER:--wrap=__io_uring_get_cqe"
      "LINKER:--wrap=read"
      "LINKER:--wrap=write"
      "LINKER:--wrap=io_uring_wait_cqe_timeout"
      "LINKER:--wrap=io_uring_wait_cqes_min_timeout")
    foreach(fixture IN ITEMS native retire setup-failure
                             publish-before-park publish-after-park idle-close
                             grant-selection reverse-ack-before reverse-ack-after
                             reverse-completion-before reverse-completion-after
                             reverse-delayed-stop reverse-idle reverse-quiet-ack
                             ack-short)
      add_test(NAME "sched-flow.uring-separate-batch-${fixture}"
        COMMAND sched-flow-uring-batch-test "${fixture}")
      set_tests_properties("sched-flow.uring-separate-batch-${fixture}"
        PROPERTIES LABELS "integration;named-uring" TIMEOUT 10)
    endforeach()
    list(APPEND io_test_targets sched-flow-uring-batch-test)
    foreach(mode IN ITEMS normal sqpoll normal-workers sqpoll-workers
                          normal-batch sqpoll-batch normal-batch-workers
                          sqpoll-batch-workers)
      add_test(NAME "sched-flow.uring-poll-${mode}-named"
        COMMAND sched-flow-files-test "poll-${mode}" "${uring_baseline_release}"
                "${uring_baseline_build}")
      set_tests_properties("sched-flow.uring-poll-${mode}-named"
        PROPERTIES LABELS named-uring TIMEOUT 20)
    endforeach()
  endif()
  list(APPEND io_test_targets sched-flow-files-test)

  foreach(test IN ITEMS sched-flow-uring-retirement-test
                        sched-flow-uring-native-test sched-flow-files-test
                        sched-flow-uring-send-test sched-flow-uring-bundle-test)
    target_include_directories("${test}" PRIVATE "${PROJECT_SOURCE_DIR}/src/io/uring")
    target_link_libraries("${test}" PRIVATE PkgConfig::SchedFlowLiburing
                          sched-flow-operation-control)
  endforeach()
  target_include_directories(sched-flow-files-test PRIVATE "${PROJECT_SOURCE_DIR}/src/io/files")
endif()

foreach(target IN LISTS io_test_targets)
  set_target_properties("${target}" PROPERTIES
    CXX_EXTENSIONS OFF
    CXX_SCAN_FOR_MODULES OFF
    COMPILE_WARNING_AS_ERROR ON
  )
  target_compile_options("${target}" PRIVATE
    "$<$<CXX_COMPILER_FRONTEND_VARIANT:GNU>:-Wall;-Wextra;-Wpedantic>"
    "$<$<CXX_COMPILER_FRONTEND_VARIANT:MSVC>:/W4>"
  )
endforeach()

get_property(consumer_multi_config GLOBAL PROPERTY GENERATOR_IS_MULTI_CONFIG)
add_test(NAME sched-flow.io-installed-consumer
  COMMAND "${CMAKE_COMMAND}"
    "-Dproducer_build=${PROJECT_BINARY_DIR}"
    "-Dproducer_libdir=${CMAKE_INSTALL_LIBDIR}"
    "-Dexpect_linux_uring=${SCHED_FLOW_BUILD_URING}"
    "-Dconsumer_named_uring=${SCHED_FLOW_TEST_NAMED_URING}"
    -Dconsumer_verbose=ON
    -Dconsumer_parallel=2
    "-Dconsumer_source=${CMAKE_CURRENT_SOURCE_DIR}/consumer"
    "-Dtest_root=${CMAKE_CURRENT_BINARY_DIR}"
    "-Dgenerator=${CMAKE_GENERATOR}"
    "-Dgenerator_platform=${CMAKE_GENERATOR_PLATFORM}"
    "-Dgenerator_toolset=${CMAKE_GENERATOR_TOOLSET}"
    "-Dmulti_config=${consumer_multi_config}"
    "-Dcompiler=${CMAKE_CXX_COMPILER}"
    "-Dconfig=$<CONFIG>"
    "-Dctest=${CMAKE_CTEST_COMMAND}"
    -P "${CMAKE_CURRENT_SOURCE_DIR}/../installed-consumer.cmake"
)
set_tests_properties(sched-flow.io-installed-consumer PROPERTIES LABELS consumer TIMEOUT 180)
if(SCHED_FLOW_TEST_NAMED_URING)
  set_property(TEST sched-flow.io-installed-consumer APPEND PROPERTY LABELS named-uring)
endif()
