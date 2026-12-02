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
add_executable(net-consumer main.cpp)
target_link_libraries(net-consumer PRIVATE sched_flow::linux_uring)
set_target_properties(net-consumer PROPERTIES CXX_EXTENSIONS OFF)
enable_testing()
if(named_uring)
  string(JSON tuple GET "${manifest}" linux_liburing tested_exact_baseline_tuples 0)
  string(JSON release GET "${tuple}" kernel_release)
  string(JSON build GET "${tuple}" kernel_build)
  add_test(NAME consumer.net-named COMMAND net-consumer pinned "${release}" "${build}")
  set_tests_properties(consumer.net-named PROPERTIES TIMEOUT 20)
else()
  add_test(NAME consumer.net COMMAND net-consumer)
  set_tests_properties(consumer.net PROPERTIES TIMEOUT 20)
  foreach(profile IN ITEMS multishot incremental)
    add_test(NAME consumer.net-${profile} COMMAND net-consumer ${profile})
    set_tests_properties(consumer.net-${profile}
      PROPERTIES TIMEOUT 20 SKIP_RETURN_CODE 77)
  endforeach()
endif()
