if(NOT CMAKE_SYSTEM_NAME STREQUAL "Linux" OR CMAKE_CROSSCOMPILING OR
   NOT CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|amd64|AMD64)$" OR
   NOT CMAKE_SIZEOF_VOID_P EQUAL 8)
  message(FATAL_ERROR "The optional Clang analyzer supports native Linux x86-64.")
endif()
if(NOT CMAKE_CXX_COMPILER_ID STREQUAL "Clang" OR
   NOT CMAKE_CXX_COMPILER_FRONTEND_VARIANT STREQUAL "GNU" OR
   NOT CMAKE_CXX_COMPILER_VERSION VERSION_EQUAL "23.1.5")
  message(FATAL_ERROR "Build the optional analyzer with Clang C++ 23.1.5.")
endif()
if(NOT IS_DIRECTORY "${Clang_DIR}")
  message(FATAL_ERROR "Set Clang_DIR to an installed Clang 23.1.5 CMake package directory.")
endif()
find_package(Clang 23.1.5 EXACT REQUIRED CONFIG
  PATHS "${Clang_DIR}" NO_DEFAULT_PATH)

add_executable(sched-flow-compiler analysis.cpp main.cpp)
target_link_libraries(sched-flow-compiler PRIVATE clang-cpp LLVM sched_flow::core)
target_include_directories(sched-flow-compiler SYSTEM PRIVATE ${CLANG_INCLUDE_DIRS})
target_include_directories(sched-flow-compiler PRIVATE "${PROJECT_SOURCE_DIR}/src/cpu/kernels")
set_target_properties(sched-flow-compiler PROPERTIES
  CXX_EXTENSIONS OFF CXX_SCAN_FOR_MODULES OFF COMPILE_WARNING_AS_ERROR ON)
target_compile_options(sched-flow-compiler PRIVATE -Wall -Wextra -Wpedantic)
