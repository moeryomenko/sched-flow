cmake_minimum_required(VERSION 4.4)
project(sched-flow-io-consumer LANGUAGES CXX)

find_package(sched-flow CONFIG REQUIRED COMPONENTS io
  PATHS "${CMAKE_PREFIX_PATH}"
  PATH_SUFFIXES "${producer_libdir}/cmake/sched-flow"
  NO_DEFAULT_PATH
)

get_target_property(features sched_flow::io INTERFACE_COMPILE_FEATURES)
get_target_property(options sched_flow::io INTERFACE_COMPILE_OPTIONS)
get_target_property(libraries sched_flow::io INTERFACE_LINK_LIBRARIES)
get_target_property(headers sched_flow::io HEADER_DIRS)
cmake_path(IS_PREFIX CMAKE_PREFIX_PATH "${headers}" NORMALIZE relocated_headers)
if(NOT "cxx_std_23" IN_LIST features OR options OR
   NOT libraries STREQUAL "sched_flow::memory" OR NOT relocated_headers)
  message(FATAL_ERROR "Unexpected installed I/O usage requirements")
endif()

file(READ "${sched-flow_FEATURE_MANIFEST}" manifest)
string(JSON exceptions GET "${manifest}" partial_modules IO exceptions)
string(JSON providers LENGTH "${manifest}" providers)
string(JSON profiles LENGTH "${manifest}" enabled_profiles)
if(TARGET sched_flow::try_schedule)
  math(EXPR profiles "${profiles} - 1")
  math(EXPR providers "${providers} - 1")
endif()
if(exceptions OR providers OR profiles)
  message(FATAL_ERROR "I/O values do not advertise a provider or execution profile")
endif()

enable_testing()
string(JSON ring_manifest_type TYPE "${manifest}" linux_liburing)
string(JSON installed_targets GET "${manifest}" targets)
string(JSON public_headers GET "${manifest}" public_headers)
if(named_uring AND NOT expect_linux_uring)
  message(FATAL_ERROR "Named FILE acceptance requires the installed Linux provider")
endif()
if(expect_linux_uring)
  if(NOT TARGET sched_flow::linux_uring)
    message(FATAL_ERROR "find_package did not load the installed Linux provider")
  endif()
  find_package(sched-flow CONFIG REQUIRED COMPONENTS linux_uring)
  get_target_property(ring_features sched_flow::linux_uring INTERFACE_COMPILE_FEATURES)
  get_target_property(ring_options sched_flow::linux_uring INTERFACE_COMPILE_OPTIONS)
  get_target_property(ring_definitions sched_flow::linux_uring INTERFACE_COMPILE_DEFINITIONS)
  get_target_property(ring_libraries sched_flow::linux_uring INTERFACE_LINK_LIBRARIES)
  get_target_property(ring_headers sched_flow::linux_uring HEADER_DIRS)
  cmake_path(IS_PREFIX CMAKE_PREFIX_PATH "${ring_headers}" NORMALIZE relocated_ring_headers)
  if(NOT "cxx_std_23" IN_LIST ring_features OR ring_options OR ring_definitions OR
     NOT relocated_ring_headers OR NOT "sched_flow::io" IN_LIST ring_libraries OR
     NOT "$<LINK_ONLY:PkgConfig::SchedFlowLiburing>" IN_LIST ring_libraries OR
     ring_libraries MATCHES "operation-control")
    message(FATAL_ERROR "Unexpected installed Linux provider usage requirements: ${ring_libraries}")
  endif()
  string(JSON installed_provider GET "${manifest}" linux_liburing installed_provider)
  string(JSON tested_tuples LENGTH "${manifest}" linux_liburing tested_exact_baseline_tuples)
  string(JSON baseline GET "${manifest}" linux_liburing interface_baseline)
  string(JSON build_pin GET "${manifest}" linux_liburing build_version_pin)
  string(JSON development_polling LENGTH "${manifest}" linux_liburing development_polling_options)
  string(JSON qualified_polling LENGTH "${manifest}" linux_liburing qualified_polling_profiles)
  string(JSON polling_fixtures LENGTH "${manifest}" linux_liburing tested_polling_fixtures)
  if(NOT installed_provider OR NOT baseline STREQUAL "LINUX-URING-7.3" OR
     NOT development_polling EQUAL 4 OR
     NOT installed_targets MATCHES "\"sched_flow::linux_uring\"" OR
     NOT public_headers MATCHES "\"sched-flow/files.hpp\"" OR
     NOT public_headers MATCHES "\"sched-flow/linux_uring.hpp\"")
    message(FATAL_ERROR "Installed FILE manifest omits provider metadata")
  endif()
  if(build_pin STREQUAL "2.15" AND CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|amd64|AMD64)$")
    if(NOT tested_tuples EQUAL 1 OR NOT qualified_polling EQUAL 3 OR
       NOT polling_fixtures EQUAL 1)
      message(FATAL_ERROR "Expected one tested A3 tuple and its FILE polling profiles")
    endif()
    string(JSON fixture GET "${manifest}" linux_liburing tested_polling_fixtures 0)
    string(JSON fixture_ring GET "${fixture}" ring)
    string(JSON fixture_activation GET "${fixture}" activation)
    string(JSON fixture_driver GET "${fixture}" storage driver)
    string(JSON fixture_poll_queues GET "${fixture}" storage poll_queues)
    if(NOT fixture_ring STREQUAL "IOPOLL" OR
       NOT fixture_activation STREQUAL "explicit_exact_tuple_development_probe" OR
       NOT fixture_driver STREQUAL "nvme" OR NOT fixture_poll_queues EQUAL 1)
      message(FATAL_ERROR "Incorrect installed A4 IOPOLL fixture")
    endif()
    string(JSON tuple GET "${manifest}" linux_liburing tested_exact_baseline_tuples 0)
    string(JSON release GET "${tuple}" kernel_release)
    string(JSON build GET "${tuple}" kernel_build)
    string(JSON machine GET "${tuple}" architecture)
    string(JSON liburing GET "${tuple}" liburing_version)
    string(JSON setup_flags GET "${tuple}" setup_flags)
    string(JSON features GET "${tuple}" features)
    string(JSON opcode_count LENGTH "${tuple}" supported_opcodes)
    string(JSON optional_count LENGTH "${tuple}" enabled_optional_profiles)
    string(JSON fixed_file GET "${tuple}" tested_optional_profiles fixed_files activation)
    string(JSON fixed_tags GET "${tuple}" tested_optional_profiles fixed_buffers resource_tags)
    string(JSON fixed_read GET "${tuple}" tested_optional_profiles fixed_buffers supported_opcodes 0)
    string(JSON fixed_write GET "${tuple}" tested_optional_profiles fixed_buffers supported_opcodes 1)
    string(JSON clone_activation GET "${tuple}" tested_optional_profiles clone_buffers activation)
    string(JSON clone_mode GET "${tuple}" tested_optional_profiles clone_buffers mode)
    string(JSON clone_empty GET "${tuple}" tested_optional_profiles clone_buffers empty_destination)
    string(JSON clone_shared GET "${tuple}" tested_optional_profiles clone_buffers shared_address_space)
    string(JSON clone_destinations GET "${tuple}" tested_optional_profiles clone_buffers max_destinations_per_source)
    string(JSON clone_read GET "${tuple}" tested_optional_profiles clone_buffers supported_opcodes 0)
    string(JSON clone_write GET "${tuple}" tested_optional_profiles clone_buffers supported_opcodes 1)
    if(NOT release STREQUAL "7.3.6-arch1-2" OR
       NOT build STREQUAL "#1 SMP PREEMPT_DYNAMIC Sat, 28 Nov 2026 21:15:57 +0000" OR
       NOT machine STREQUAL "x86_64" OR NOT liburing STREQUAL build_pin OR
       NOT setup_flags STREQUAL "0x13040" OR NOT features STREQUAL "0x3ffff" OR
       NOT opcode_count EQUAL 13 OR optional_count OR
       NOT fixed_file STREQUAL "explicit" OR NOT fixed_tags OR
        NOT fixed_read STREQUAL "READ_FIXED" OR NOT fixed_write STREQUAL "WRITE_FIXED" OR
        NOT clone_activation STREQUAL "explicit" OR NOT clone_mode STREQUAL "whole_table" OR
        NOT clone_empty OR NOT clone_shared OR NOT clone_destinations EQUAL 1 OR
        NOT clone_read STREQUAL "READ_FIXED" OR NOT clone_write STREQUAL "WRITE_FIXED")
      message(FATAL_ERROR "Incorrect installed A3 tuple or observed qualification metadata")
    endif()
  elseif(tested_tuples OR qualified_polling OR polling_fixtures OR named_uring)
    message(FATAL_ERROR "This package has no matching named io_uring tuple")
  endif()
  add_executable(io-linux-files files.cpp)
  target_link_libraries(io-linux-files PRIVATE sched_flow::linux_uring)
  # The submission observer reads liburing SQEs; keep the installed target
  # responsible for linking the actual liburing implementation.
  target_include_directories(io-linux-files SYSTEM PRIVATE
    "$<TARGET_PROPERTY:PkgConfig::SchedFlowLiburing,INTERFACE_INCLUDE_DIRECTORIES>")
  target_link_options(io-linux-files PRIVATE "LINKER:--wrap=io_uring_submit")
  set_target_properties(io-linux-files PROPERTIES CXX_EXTENSIONS OFF CXX_SCAN_FOR_MODULES OFF)
  if(named_uring)
    add_test(NAME consumer.linux-files-named COMMAND io-linux-files pinned "${release}" "${build}")
    add_test(NAME consumer.linux-fixed-named COMMAND io-linux-files fixed-pinned "${release}" "${build}")
    add_test(NAME consumer.linux-clone-named COMMAND io-linux-files clone-pinned "${release}" "${build}")
  else()
    add_test(NAME consumer.linux-files COMMAND io-linux-files development)
  endif()
else()
  if(TARGET sched_flow::linux_uring OR NOT ring_manifest_type STREQUAL "NULL" OR
     installed_targets MATCHES "\"sched_flow::linux_uring\"" OR
     EXISTS "${sched-flow_DIR}/sched-flow-linux-uring-targets.cmake" OR
     EXISTS "${headers}/sched-flow/files.hpp" OR
     EXISTS "${headers}/sched-flow/linux_uring.hpp")
    message(FATAL_ERROR "Package without Linux support exposes FILE provider features")
  endif()
  find_package(sched-flow CONFIG QUIET COMPONENTS linux_uring)
  if(sched-flow_FOUND)
    message(FATAL_ERROR "Unavailable required Linux component was accepted")
  endif()
endif()

foreach(mode IN ITEMS hosted no-exceptions)
  add_executable(io-${mode} main.cpp)
  target_link_libraries(io-${mode} PRIVATE sched_flow::io)
  set_target_properties(io-${mode} PROPERTIES CXX_EXTENSIONS OFF CXX_SCAN_FOR_MODULES OFF)
  if(mode STREQUAL "no-exceptions")
    target_compile_definitions(io-${mode} PRIVATE TEST_WITHOUT_EXCEPTIONS)
    target_compile_options(io-${mode} PRIVATE
      "$<$<CXX_COMPILER_FRONTEND_VARIANT:GNU>:-fno-exceptions>"
      "$<$<CXX_COMPILER_FRONTEND_VARIANT:MSVC>:/EHs-;/EHc->"
    )
  endif()
  add_test(NAME consumer.io-${mode} COMMAND io-${mode})
endforeach()
