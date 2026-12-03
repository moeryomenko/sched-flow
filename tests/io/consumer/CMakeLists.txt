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
if(exceptions OR providers OR NOT profiles EQUAL 1)
  message(FATAL_ERROR "Unexpected provider or profile inventory for portable I/O")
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
  find_package(sched-flow CONFIG REQUIRED COMPONENTS linux_uring extensions hosted)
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
  string(JSON baseline GET "${manifest}" linux_liburing interface_baseline)
  string(JSON build_pin GET "${manifest}" linux_liburing build_version_pin)
  string(JSON polling LENGTH "${manifest}" linux_liburing polling_options)
  string(JSON polling_options GET "${manifest}" linux_liburing polling_options)
  string(JSON development_polling_options GET "${manifest}" linux_liburing development_polling_options)
  string(JSON polling_entry_points GET "${manifest}" linux_liburing separate_file_batch_issuer entry_points)
  string(JSON validation GET "${manifest}" linux_liburing runtime_validation)
  if(NOT installed_provider OR NOT baseline STREQUAL "Linux io_uring" OR
     NOT polling EQUAL 4 OR NOT polling_options STREQUAL development_polling_options OR
     NOT polling_entry_points MATCHES "\"start_polling_with_capabilities\"" OR
     NOT validation STREQUAL "live_capabilities_with_optional_kernel_pin" OR
     NOT build_pin VERSION_EQUAL SchedFlowLiburing_VERSION OR
     NOT installed_targets MATCHES "\"sched_flow::linux_uring\"" OR
     NOT public_headers MATCHES "\"sched-flow/files.hpp\"" OR
     NOT public_headers MATCHES "\"sched-flow/linux_uring.hpp\"")
    message(FATAL_ERROR "Installed FILE manifest omits provider metadata")
  endif()
  if(manifest MATCHES "\"(tested_exact[^\" ]*tuples|qualified_polling_profiles|tested_polling_fixtures|kernel_release|kernel_build|qemu_version)\"")
    message(FATAL_ERROR "Installed FILE manifest contains qualification data")
  endif()
  add_executable(io-linux-files files.cpp)
  target_link_libraries(io-linux-files PRIVATE sched_flow::linux_uring)
  # The submission observer reads liburing SQEs; keep the installed target
  # responsible for linking the actual liburing implementation.
  target_include_directories(io-linux-files SYSTEM PRIVATE
    "$<TARGET_PROPERTY:PkgConfig::SchedFlowLiburing,INTERFACE_INCLUDE_DIRECTORIES>")
  target_link_options(io-linux-files PRIVATE "LINKER:--wrap=io_uring_submit")
  set_target_properties(io-linux-files PROPERTIES CXX_EXTENSIONS OFF CXX_SCAN_FOR_MODULES OFF)
  add_test(NAME consumer.linux-files COMMAND io-linux-files capabilities)
  add_executable(io-linux-file-delivery file_delivery.cpp)
  target_link_libraries(io-linux-file-delivery PRIVATE
    sched_flow::linux_uring sched_flow::extensions sched_flow::hosted)
  set_target_properties(io-linux-file-delivery PROPERTIES CXX_EXTENSIONS OFF CXX_SCAN_FOR_MODULES OFF)
  add_test(NAME consumer.linux-file-delivery COMMAND io-linux-file-delivery)
  set_tests_properties(consumer.linux-file-delivery PROPERTIES TIMEOUT 20)
  string(JSON nic_enabled GET "${manifest}" linux_liburing hardware_zero_copy_receive enabled)
  string(JSON nic_interface GET "${manifest}" linux_liburing hardware_zero_copy_receive build_interface)
  if(nic_enabled)
    message(FATAL_ERROR "Installed manifest overstates hardware receive support")
  endif()
  add_executable(io-linux-nic-support uring_nic.cpp)
  target_link_libraries(io-linux-nic-support PRIVATE sched_flow::linux_uring)
  set_target_properties(io-linux-nic-support PROPERTIES CXX_EXTENSIONS OFF CXX_SCAN_FOR_MODULES OFF)
  add_test(NAME consumer.linux-nic-support COMMAND io-linux-nic-support "${nic_interface}")
  if(named_uring)
    include("${named_uring_fixture}")
    require_named_uring("${build_pin}")
    set(release "${uring_baseline_release}")
    set(build "${uring_baseline_build}")
    add_test(NAME consumer.linux-files-named COMMAND io-linux-files pinned "${release}" "${build}")
    add_test(NAME consumer.linux-fixed-named COMMAND io-linux-files fixed-pinned "${release}" "${build}")
    add_test(NAME consumer.linux-clone-named COMMAND io-linux-files clone-pinned "${release}" "${build}")
    add_test(NAME consumer.linux-fixed COMMAND io-linux-files fixed)
    add_test(NAME consumer.linux-clone COMMAND io-linux-files clone)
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
