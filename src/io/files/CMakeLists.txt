add_library(sched-flow-linux-files STATIC file.cpp file_provider.hpp)
target_sources(sched-flow-linux-files PUBLIC
  FILE_SET HEADERS
  BASE_DIRS "${PROJECT_SOURCE_DIR}/include"
  FILES "${PROJECT_SOURCE_DIR}/include/sched-flow/files.hpp"
)
target_link_libraries(sched-flow-linux-files PUBLIC sched-flow-linux-uring)
target_include_directories(sched-flow-linux-files PUBLIC
  "$<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}>")
target_compile_features(sched-flow-linux-files PUBLIC cxx_std_23)
target_compile_options(sched-flow-linux-files PRIVATE -Wall -Wextra -Wpedantic)
set_target_properties(sched-flow-linux-files PROPERTIES
  CXX_EXTENSIONS OFF
  CXX_SCAN_FOR_MODULES OFF
  COMPILE_WARNING_AS_ERROR ON
  POSITION_INDEPENDENT_CODE ON
)
