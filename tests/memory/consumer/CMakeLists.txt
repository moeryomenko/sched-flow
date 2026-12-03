cmake_minimum_required(VERSION 4.4)
project(sched-flow-memory-consumer LANGUAGES CXX)

find_package(sched-flow CONFIG REQUIRED COMPONENTS memory
  PATHS "${CMAKE_PREFIX_PATH}"
  PATH_SUFFIXES "${producer_libdir}/cmake/sched-flow"
  NO_DEFAULT_PATH
)

get_target_property(features sched_flow::memory INTERFACE_COMPILE_FEATURES)
get_target_property(options sched_flow::memory INTERFACE_COMPILE_OPTIONS)
get_target_property(libraries sched_flow::memory INTERFACE_LINK_LIBRARIES)
get_target_property(includes sched_flow::memory INTERFACE_INCLUDE_DIRECTORIES)
get_target_property(headers sched_flow::memory HEADER_DIRS)
cmake_path(IS_PREFIX CMAKE_PREFIX_PATH "${headers}" NORMALIZE relocated_headers)
if(NOT "cxx_std_23" IN_LIST features OR options OR NOT includes OR
   NOT libraries STREQUAL "sched_flow::core;$<LINK_ONLY:Threads::Threads>" OR
   NOT relocated_headers)
  message(FATAL_ERROR "Unexpected installed memory usage requirements")
endif()

file(READ "${sched-flow_FEATURE_MANIFEST}" manifest)
string(JSON caller_backed GET "${manifest}" partial_modules MEMORY caller_backed)
string(JSON exceptions GET "${manifest}" partial_modules MEMORY exceptions)
string(JSON service GET "${manifest}" partial_modules MEMORY independent_arena_service)
string(JSON native GET "${manifest}" partial_modules MEMORY native_linux_arena_backend)
string(JSON profiles LENGTH "${manifest}" enabled_profiles)
if(TARGET sched_flow::try_schedule)
  math(EXPR profiles "${profiles} - 1")
endif()
if(NOT caller_backed OR exceptions OR NOT profiles EQUAL 1 OR
   (CMAKE_SYSTEM_NAME STREQUAL "Linux" AND (NOT service OR NOT native)) OR
   (NOT CMAKE_SYSTEM_NAME STREQUAL "Linux" AND (service OR native)))
  message(FATAL_ERROR "Unexpected memory feature manifest")
endif()

enable_testing()
foreach(mode IN ITEMS hosted no-exceptions)
  add_executable(memory-${mode} main.cpp)
  target_link_libraries(memory-${mode} PRIVATE sched_flow::memory)
  set_target_properties(memory-${mode} PROPERTIES CXX_EXTENSIONS OFF CXX_SCAN_FOR_MODULES OFF)
  if(mode STREQUAL "no-exceptions")
    target_compile_definitions(memory-${mode} PRIVATE TEST_WITHOUT_EXCEPTIONS)
    target_compile_options(memory-${mode} PRIVATE
      "$<$<CXX_COMPILER_FRONTEND_VARIANT:GNU>:-fno-exceptions>"
      "$<$<CXX_COMPILER_FRONTEND_VARIANT:MSVC>:/EHs-;/EHc->"
    )
  endif()
  add_test(NAME consumer.memory-${mode} COMMAND memory-${mode})
endforeach()
