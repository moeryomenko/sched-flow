if(TARGET sched_flow::linux_uring)
  # FILE owns the common optional target and export. NET contributes its
  # sources and public header without exporting another native library.
  target_sources(sched-flow-linux-uring
    PRIVATE sockets.cpp consumer.cpp streams/streams.cpp hardware_receive.cpp
    PUBLIC
      FILE_SET HEADERS
      BASE_DIRS "${PROJECT_SOURCE_DIR}/include"
      FILES "${PROJECT_SOURCE_DIR}/include/sched-flow/linux_uring/net.hpp"
  )
  target_include_directories(sched-flow-linux-uring PRIVATE
    "${PROJECT_SOURCE_DIR}/src/io"
    "${CMAKE_CURRENT_SOURCE_DIR}"
  )
  add_library(sched-flow-linux-net ALIAS sched-flow-linux-uring)
else()
  add_library(sched-flow-linux-net STATIC sockets.cpp consumer.cpp streams/streams.cpp)
  target_link_libraries(sched-flow-linux-net PUBLIC sched-flow-linux-uring)
  target_include_directories(sched-flow-linux-net
    PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}"
    PRIVATE "${PROJECT_SOURCE_DIR}/src/io"
  )
  target_compile_features(sched-flow-linux-net PUBLIC cxx_std_23)
  set_target_properties(sched-flow-linux-net PROPERTIES
    CXX_EXTENSIONS OFF
    CXX_SCAN_FOR_MODULES OFF
    COMPILE_WARNING_AS_ERROR ON
    POSITION_INDEPENDENT_CODE ON
  )
  target_compile_options(sched-flow-linux-net PRIVATE -Wall -Wextra -Wpedantic)
endif()
