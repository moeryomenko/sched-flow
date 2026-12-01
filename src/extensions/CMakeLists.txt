add_library(sched-flow-extensions INTERFACE)
add_library(sched_flow::extensions ALIAS sched-flow-extensions)
set_target_properties(sched-flow-extensions PROPERTIES EXPORT_NAME extensions)
target_link_libraries(sched-flow-extensions INTERFACE sched_flow::core)
target_sources(sched-flow-extensions
  INTERFACE
    FILE_SET HEADERS
    BASE_DIRS "${PROJECT_SOURCE_DIR}/include"
    FILES
      "${PROJECT_SOURCE_DIR}/include/sched-flow/ext/queue.hpp"
      "${PROJECT_SOURCE_DIR}/include/sched-flow/ext/cleanup.hpp"
      "${PROJECT_SOURCE_DIR}/include/sched-flow/ext/scope.hpp"
      "${PROJECT_SOURCE_DIR}/include/sched-flow/detail/scope-spawn.hpp"
      "${PROJECT_SOURCE_DIR}/include/sched-flow/ext/time.hpp"
      "${PROJECT_SOURCE_DIR}/include/sched-flow/ext/handoff.hpp"
)
if(SCHED_FLOW_ENABLE_BULK)
  target_sources(sched-flow-extensions INTERFACE
    FILE_SET HEADERS
    FILES "${PROJECT_SOURCE_DIR}/include/sched-flow/ext/bulk.hpp"
  )
endif()
