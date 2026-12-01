cmake_minimum_required(VERSION 4.4)
project(SchedFlow VERSION 0.1.0 LANGUAGES CXX)

include(GNUInstallDirs)
include(CTest)

include(cmake/Toolchain.cmake)
add_subdirectory(src/core)
add_subdirectory(src/memory)
add_subdirectory(src/control)
add_subdirectory(src/flow)
include(cmake/Install.cmake)

if(BUILD_TESTING)
  add_subdirectory(tests)
endif()

if(PROJECT_IS_TOP_LEVEL)
  add_subdirectory(examples)
  set(CPACK_GENERATOR TGZ)
  set(CPACK_PACKAGE_NAME sched-flow)
  set(CPACK_PACKAGE_VERSION "${PROJECT_VERSION}")
  include(CPack)
endif()
