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
