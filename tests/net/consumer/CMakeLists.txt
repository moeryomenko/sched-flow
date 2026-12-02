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
string(JSON named_physical_entries GET "${manifest}" linux_liburing bundle_profiles named_send_physical_entries)
string(JSON named_segments_per_lease GET "${manifest}" linux_liburing bundle_profiles named_send_segments_per_lease)
string(JSON named_cq_bound GET "${manifest}" linux_liburing bundle_profiles named_extra_cqes)
if(NOT default_bundle STREQUAL "disabled" OR NOT certified_bundle EQUAL 0 OR
   NOT bundle_receive_bound EQUAL 2 OR NOT bundle_send_bound EQUAL 4 OR
   NOT bundle_receive_groups EQUAL 8 OR NOT bundle_active_sends EQUAL 1 OR
   NOT bundle_cq_bound EQUAL 3 OR NOT named_physical_entries EQUAL 512 OR
   NOT named_segments_per_lease EQUAL 128 OR NOT named_cq_bound EQUAL 511)
  message(FATAL_ERROR "Installed bundle selection, certification, or budgets do not match.")
endif()
add_executable(net-consumer main.cpp)
target_link_libraries(net-consumer PRIVATE sched_flow::linux_uring)
set_target_properties(net-consumer PROPERTIES CXX_EXTENSIONS OFF)
enable_testing()
if(named_uring)
  target_compile_definitions(net-consumer PRIVATE SCHED_FLOW_TEST_BUNDLE_EVENTS)
  target_link_options(net-consumer PRIVATE
    "LINKER:--wrap=io_uring_submit" "LINKER:--wrap=io_uring_peek_batch_cqe"
    "LINKER:--wrap=io_uring_free_buf_ring")
  string(JSON tuple GET "${manifest}" linux_liburing tested_exact_baseline_tuples 0)
  string(JSON release GET "${tuple}" kernel_release)
  string(JSON build GET "${tuple}" kernel_build)
  string(JSON direct_activation GET "${tuple}" tested_optional_profiles direct_accept activation)
  if(NOT direct_activation STREQUAL "explicit")
    message(FATAL_ERROR "The named tuple is missing its direct accept qualification.")
  endif()
  string(JSON enabled_optional LENGTH "${tuple}" enabled_optional_profiles)
  if(NOT enabled_optional EQUAL 0)
    message(FATAL_ERROR "The named default tuple must leave optional profiles disabled.")
  endif()
  add_test(NAME consumer.net-named COMMAND net-consumer pinned "${release}" "${build}")
  add_test(NAME consumer.net-direct-named COMMAND net-consumer direct "${release}" "${build}")
  add_test(NAME consumer.net-bundle-named
    COMMAND net-consumer pinned-bundle "${release}" "${build}")
  set_tests_properties(consumer.net-named consumer.net-direct-named consumer.net-bundle-named
    PROPERTIES TIMEOUT 20)
else()
  add_test(NAME consumer.net COMMAND net-consumer)
  set_tests_properties(consumer.net PROPERTIES TIMEOUT 20)
  foreach(profile IN ITEMS multishot incremental)
    add_test(NAME consumer.net-${profile} COMMAND net-consumer ${profile})
    set_tests_properties(consumer.net-${profile}
      PROPERTIES TIMEOUT 20 SKIP_RETURN_CODE 77)
  endforeach()
endif()
