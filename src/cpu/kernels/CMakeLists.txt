target_sources(sched-flow-hosted
  PRIVATE kernels.cpp platform.cpp
  PUBLIC
    FILE_SET HEADERS
    BASE_DIRS "${PROJECT_SOURCE_DIR}/include"
    FILES "${PROJECT_SOURCE_DIR}/include/sched-flow/cpu.hpp"
)
target_include_directories(sched-flow-hosted PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}")

if(CMAKE_SYSTEM_NAME STREQUAL "Linux" AND
   CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|amd64|AMD64)$" AND
   CMAKE_SIZEOF_VOID_P EQUAL 8 AND
   CMAKE_CXX_COMPILER_ID MATCHES "^(GNU|Clang)$" AND
   CMAKE_CXX_COMPILER_FRONTEND_VARIANT STREQUAL "GNU")
  target_compile_definitions(sched-flow-hosted PRIVATE SCHED_FLOW_NATIVE_VECTOR=1)
  target_compile_options(sched-flow-hosted PRIVATE
    -march=x86-64 -mno-avx -mno-avx2 -mno-fma -mno-avx512f -fno-lto)
  set_target_properties(sched-flow-hosted PROPERTIES
    INTERPROCEDURAL_OPTIMIZATION OFF)

  function(add_sched_flow_isa name source)
    set(target "sched-flow-kernel-${name}")
    add_library("${target}" OBJECT "${source}")
    set_target_properties("${target}" PROPERTIES
      CXX_EXTENSIONS OFF CXX_SCAN_FOR_MODULES OFF COMPILE_WARNING_AS_ERROR ON
      POSITION_INDEPENDENT_CODE ON INTERPROCEDURAL_OPTIMIZATION OFF)
    target_link_libraries("${target}" PRIVATE
      sched-flow sched-flow-memory sched-flow-cpu-admission)
    target_include_directories("${target}" PRIVATE
      "${CMAKE_CURRENT_SOURCE_DIR}/../workers")
    target_compile_options("${target}" PRIVATE
      -Wall -Wextra -Wpedantic -march=x86-64 -fno-lto -fno-fast-math
      -ffp-contract=off -frounding-math ${ARGN})
    target_sources(sched-flow-hosted PRIVATE $<TARGET_OBJECTS:${target}>)
  endfunction()

  add_sched_flow_isa(avx2 avx2.cpp -mavx2 -mno-fma -mno-avx512f)
  add_sched_flow_isa(fma fma.cpp -mavx2 -mfma -mno-avx512f)
  add_sched_flow_isa(avx512 avx512.cpp -mno-fma -mavx512f)
else()
  target_compile_definitions(sched-flow-hosted PRIVATE SCHED_FLOW_NATIVE_VECTOR=0)
endif()
