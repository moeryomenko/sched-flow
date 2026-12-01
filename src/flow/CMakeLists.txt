add_library(sched-flow-flow STATIC)
add_library(sched_flow::flow ALIAS sched-flow-flow)
set_target_properties(sched-flow-flow PROPERTIES
  EXPORT_NAME flow
  CXX_EXTENSIONS OFF
  CXX_SCAN_FOR_MODULES OFF
  COMPILE_WARNING_AS_ERROR ON
  POSITION_INDEPENDENT_CODE ON
)
target_link_libraries(sched-flow-flow PUBLIC sched_flow::memory)
target_compile_features(sched-flow-flow PUBLIC cxx_std_23)
target_compile_options(sched-flow-flow PRIVATE
  "$<$<CXX_COMPILER_FRONTEND_VARIANT:GNU>:-Wall;-Wextra;-Wpedantic;-fno-exceptions>"
  "$<$<CXX_COMPILER_FRONTEND_VARIANT:MSVC>:/W4;/EHs-;/EHc->"
)
target_sources(sched-flow-flow
  PRIVATE frontier.cpp
  PUBLIC
    FILE_SET HEADERS
    BASE_DIRS "${PROJECT_SOURCE_DIR}/include"
    FILES "${PROJECT_SOURCE_DIR}/include/sched-flow/flow.hpp"
)
