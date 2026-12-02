if(NOT CMAKE_SYSTEM_NAME STREQUAL "Linux")
  message(FATAL_ERROR "SCHED_FLOW_ENABLE_TRANSPORT requires Linux.")
endif()

find_package(OpenSSL 3.0 REQUIRED COMPONENTS SSL)
find_package(c-ares 1.34.9 REQUIRED CONFIG)
set(SCHED_FLOW_TRANSPORT_OPENSSL_VERSION "${OpenSSL_VERSION}" PARENT_SCOPE)
set(SCHED_FLOW_TRANSPORT_CARES_VERSION "${c-ares_VERSION}" PARENT_SCOPE)

add_library(sched-flow-transport STATIC)
add_library(sched_flow::transport ALIAS sched-flow-transport)
set_target_properties(sched-flow-transport PROPERTIES
  EXPORT_NAME transport
  CXX_EXTENSIONS OFF
  CXX_SCAN_FOR_MODULES OFF
  COMPILE_WARNING_AS_ERROR ON
  POSITION_INDEPENDENT_CODE ON
)
target_compile_features(sched-flow-transport PUBLIC cxx_std_23)
target_compile_options(sched-flow-transport PRIVATE -Wall -Wextra -Wpedantic)
target_include_directories(sched-flow-transport PRIVATE "${PROJECT_SOURCE_DIR}/src/io")
target_link_libraries(sched-flow-transport
  PUBLIC sched_flow::io
  PRIVATE OpenSSL::SSL c-ares::cares
)
target_sources(sched-flow-transport
  PRIVATE messages.cpp tls.cpp transport.cpp provider.hpp
  PUBLIC FILE_SET HEADERS
    BASE_DIRS "${PROJECT_SOURCE_DIR}/include"
    FILES "${PROJECT_SOURCE_DIR}/include/sched-flow/transport.hpp"
)
