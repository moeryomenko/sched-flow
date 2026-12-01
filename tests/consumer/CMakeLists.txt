cmake_minimum_required(VERSION 4.4)
project(sched-flow-consumer LANGUAGES CXX)

find_package(sched-flow CONFIG REQUIRED)

set(prefix "${CMAKE_PREFIX_PATH}")
set(package_dir "${sched-flow_DIR}")
cmake_path(IS_PREFIX prefix "${package_dir}" NORMALIZE relocated)
if(NOT relocated)
  message(FATAL_ERROR "Resolved package outside moved prefix: ${package_dir}")
endif()

get_target_property(compile_features sched_flow::core INTERFACE_COMPILE_FEATURES)
get_target_property(compile_options sched_flow::core INTERFACE_COMPILE_OPTIONS)
get_target_property(link_libraries sched_flow::core INTERFACE_LINK_LIBRARIES)
get_target_property(include_dirs sched_flow::core INTERFACE_INCLUDE_DIRECTORIES)
get_target_property(header_dirs sched_flow::core HEADER_DIRS)
cmake_path(IS_PREFIX prefix "${header_dirs}" NORMALIZE relocated_headers)
if(NOT "cxx_std_23" IN_LIST compile_features OR compile_options OR link_libraries OR
   NOT include_dirs OR NOT relocated_headers)
  message(FATAL_ERROR "Unexpected installed target usage requirements")
endif()

file(READ "${sched-flow_FEATURE_MANIFEST}" features)
file(READ "${sched-flow_TOOLCHAIN_MANIFEST}" toolchain)
string(JSON library_version GET "${features}" library_version)
string(JSON status GET "${features}" implementation_status)
string(JSON profile_count LENGTH "${features}" enabled_profiles)
string(JSON module_count LENGTH "${features}" enabled_modules)
string(JSON provider_count LENGTH "${features}" providers)
string(JSON compiler_id GET "${toolchain}" compiler id)
string(JSON compiler_version GET "${toolchain}" compiler version)
string(JSON std_expected GET "${toolchain}" producer_probe std_expected)
if(NOT library_version STREQUAL sched-flow_VERSION OR
   NOT status STREQUAL "package-bootstrap" OR profile_count OR module_count OR provider_count OR
   NOT compiler_id STREQUAL CMAKE_CXX_COMPILER_ID OR
   NOT compiler_version STREQUAL CMAKE_CXX_COMPILER_VERSION OR NOT std_expected)
  message(FATAL_ERROR "Unexpected installed package manifests")
endif()

add_executable(consumer main.cpp)
set_target_properties(consumer PROPERTIES CXX_EXTENSIONS OFF CXX_SCAN_FOR_MODULES OFF)
target_link_libraries(consumer PRIVATE sched_flow::core)
target_compile_definitions(consumer PRIVATE "EXPECTED_VERSION=\"${sched-flow_VERSION}\"")

enable_testing()
add_test(NAME consumer.runs COMMAND consumer)
