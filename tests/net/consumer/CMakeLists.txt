cmake_minimum_required(VERSION 4.4)
project(SchedFlowNetConsumer LANGUAGES CXX)

if(producer_libdir)
  # The relocation test supplies the moved prefix and the producer's libdir.
  find_package(sched-flow CONFIG REQUIRED COMPONENTS linux_uring
    PATHS "${CMAKE_PREFIX_PATH}"
    PATH_SUFFIXES "${producer_libdir}/cmake/sched-flow"
    NO_DEFAULT_PATH
  )
else()
  find_package(sched-flow CONFIG REQUIRED COMPONENTS linux_uring)
endif()
file(READ "${sched-flow_DIR}/features.json" manifest)
string(JSON default_receive GET "${manifest}" linux_liburing receive_stream_profiles default)
string(JSON certified_receive LENGTH "${manifest}" linux_liburing receive_stream_profiles certified_optional_profiles)
if(NOT default_receive STREQUAL "one_shot" OR NOT certified_receive EQUAL 0)
  message(FATAL_ERROR "Installed receive profile certification does not match the implementation.")
endif()
string(JSON default_accept GET "${manifest}" linux_liburing direct_accept default)
string(JSON direct_slots GET "${manifest}" linux_liburing direct_accept slots)
if(NOT default_accept STREQUAL "disabled" OR NOT direct_slots EQUAL 2)
  message(FATAL_ERROR "Installed direct accept metadata does not match the implementation.")
endif()
string(JSON default_bundle GET "${manifest}" linux_liburing bundle_profiles default)
string(JSON certified_bundle LENGTH "${manifest}" linux_liburing bundle_profiles certified_optional_profiles)
string(JSON bundle_receive_bound GET "${manifest}" linux_liburing bundle_profiles receive_entries_per_group)
string(JSON bundle_send_bound GET "${manifest}" linux_liburing bundle_profiles send_entries_per_batch)
string(JSON bundle_receive_groups GET "${manifest}" linux_liburing bundle_profiles receive_groups)
string(JSON bundle_active_sends GET "${manifest}" linux_liburing bundle_profiles send_batches_per_context)
string(JSON bundle_cq_bound GET "${manifest}" linux_liburing bundle_profiles extra_cqes)
string(JSON segmented_entries GET "${manifest}" linux_liburing bundle_profiles segmented_send_physical_entries)
string(JSON segments_per_lease GET "${manifest}" linux_liburing bundle_profiles segments_per_lease)
string(JSON segmented_cq_bound GET "${manifest}" linux_liburing bundle_profiles segmented_extra_cqes)
string(JSON named_physical_entries GET "${manifest}" linux_liburing bundle_profiles named_send_physical_entries)
string(JSON named_segments_per_lease GET "${manifest}" linux_liburing bundle_profiles named_send_segments_per_lease)
string(JSON named_cq_bound GET "${manifest}" linux_liburing bundle_profiles named_extra_cqes)
if(NOT default_bundle STREQUAL "disabled" OR NOT certified_bundle EQUAL 0 OR
   NOT bundle_receive_bound EQUAL 2 OR NOT bundle_send_bound EQUAL 4 OR
   NOT bundle_receive_groups EQUAL 8 OR NOT bundle_active_sends EQUAL 1 OR
   NOT bundle_cq_bound EQUAL 3 OR NOT segmented_entries EQUAL 512 OR
   NOT segments_per_lease EQUAL 128 OR NOT segmented_cq_bound EQUAL 511 OR
   NOT named_physical_entries EQUAL segmented_entries OR
   NOT named_segments_per_lease EQUAL segments_per_lease OR
   NOT named_cq_bound EQUAL segmented_cq_bound)
  message(FATAL_ERROR "Installed bundle selection, certification, or budgets do not match.")
endif()
add_executable(net-consumer main.cpp)
target_link_libraries(net-consumer PRIVATE sched_flow::linux_uring)
set_target_properties(net-consumer PROPERTIES CXX_EXTENSIONS OFF)
enable_testing()
add_test(NAME consumer.net COMMAND net-consumer)
set_tests_properties(consumer.net PROPERTIES TIMEOUT 20)
string(JSON zcrx_interface GET "${manifest}" linux_liburing hardware_zero_copy_receive build_interface)
string(JSON zcrx_default GET "${manifest}" linux_liburing hardware_zero_copy_receive enabled)
if(zcrx_default)
  message(FATAL_ERROR "Hardware receive must remain off by default.")
endif()
add_executable(net-hardware-receive-consumer hardware_receive.cpp)
target_link_libraries(net-hardware-receive-consumer PRIVATE sched_flow::linux_uring)
set_target_properties(net-hardware-receive-consumer PROPERTIES CXX_EXTENSIONS OFF)
add_test(NAME consumer.net-hardware-receive COMMAND net-hardware-receive-consumer "${zcrx_interface}")
set_tests_properties(consumer.net-hardware-receive PROPERTIES TIMEOUT 20)
if(named_uring)
  target_compile_definitions(net-consumer PRIVATE SCHED_FLOW_TEST_BUNDLE_EVENTS)
  target_link_options(net-consumer PRIVATE
    "LINKER:--wrap=io_uring_submit" "LINKER:--wrap=io_uring_peek_batch_cqe"
    "LINKER:--wrap=io_uring_free_buf_ring")
  include("${named_uring_fixture}")
  string(JSON liburing GET "${manifest}" linux_liburing build_version_pin)
  require_named_uring("${liburing}")
  set(release "${uring_baseline_release}")
  set(build "${uring_baseline_build}")
  add_test(NAME consumer.net-named COMMAND net-consumer pinned "${release}" "${build}")
  add_test(NAME consumer.net-direct-named COMMAND net-consumer direct "${release}" "${build}")
  add_test(NAME consumer.net-bundle-named
    COMMAND net-consumer pinned-bundle "${release}" "${build}")
  add_test(NAME consumer.net-direct COMMAND net-consumer direct)
  add_test(NAME consumer.net-bundle COMMAND net-consumer segmented-bundle)
  set_tests_properties(consumer.net-named consumer.net-direct-named consumer.net-bundle-named
    consumer.net-direct consumer.net-bundle
    PROPERTIES TIMEOUT 20)
else()
  foreach(profile IN ITEMS multishot incremental)
    add_test(NAME consumer.net-${profile} COMMAND net-consumer ${profile})
    set_tests_properties(consumer.net-${profile}
      PROPERTIES TIMEOUT 20 SKIP_RETURN_CODE 77)
  endforeach()
endif()
