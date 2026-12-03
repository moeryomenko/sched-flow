cmake_minimum_required(VERSION 4.4)
if(CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
  project(SchedFlowProviderConsumer LANGUAGES C CXX)
  enable_testing()
  if(producer_libdir)
    find_package(sched-flow CONFIG REQUIRED COMPONENTS runtime
      PATHS "${CMAKE_PREFIX_PATH}"
      PATH_SUFFIXES "${producer_libdir}/cmake/sched-flow"
      NO_DEFAULT_PATH)
  else()
    find_package(sched-flow CONFIG REQUIRED COMPONENTS runtime)
  endif()
else()
  enable_language(C)
endif()

add_library(sched-flow-provider-fixture MODULE module.cpp)
target_include_directories(sched-flow-provider-fixture PRIVATE
  "$<TARGET_PROPERTY:sched_flow::runtime,INTERFACE_INCLUDE_DIRECTORIES>")
target_compile_features(sched-flow-provider-fixture PRIVATE cxx_std_23)

add_executable(sched-flow-runtime-provider-linked-test provider.cpp linked.c)
target_link_libraries(sched-flow-runtime-provider-linked-test PRIVATE sched_flow::runtime)
target_compile_features(sched-flow-runtime-provider-linked-test PRIVATE c_std_17)

add_executable(sched-flow-runtime-provider-module-test module-host.cpp)
target_link_libraries(sched-flow-runtime-provider-module-test PRIVATE
  sched_flow::runtime ${CMAKE_DL_LIBS})
add_dependencies(sched-flow-runtime-provider-module-test sched-flow-provider-fixture)

foreach(target IN ITEMS sched-flow-provider-fixture
    sched-flow-runtime-provider-linked-test sched-flow-runtime-provider-module-test)
  set_target_properties("${target}" PROPERTIES CXX_EXTENSIONS OFF
    CXX_SCAN_FOR_MODULES OFF C_EXTENSIONS OFF COMPILE_WARNING_AS_ERROR ON)
  target_compile_options("${target}" PRIVATE -Wall -Wextra -Wpedantic
    "$<$<COMPILE_LANGUAGE:CXX>:-fno-exceptions>")
endforeach()

add_test(NAME sched-flow.runtime-provider-registration
  COMMAND sched-flow-runtime-provider-linked-test registration)
add_test(NAME sched-flow.runtime-provider-linked
  COMMAND sched-flow-runtime-provider-linked-test linked)
add_test(NAME sched-flow.runtime-provider-module
  COMMAND sched-flow-runtime-provider-module-test "$<TARGET_FILE:sched-flow-provider-fixture>")
set_tests_properties(sched-flow.runtime-provider-registration
  sched-flow.runtime-provider-linked sched-flow.runtime-provider-module
  PROPERTIES LABELS "integration;provider" TIMEOUT 20)
