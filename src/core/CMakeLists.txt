set(generated_include_dir "${PROJECT_BINARY_DIR}/include")
configure_file(
  "${PROJECT_SOURCE_DIR}/cmake/version.hpp.in"
  "${generated_include_dir}/sched-flow/version.hpp"
  @ONLY
)

find_package(Threads REQUIRED)

add_library(sched-flow INTERFACE)
add_library(sched_flow::core ALIAS sched-flow)
set_target_properties(sched-flow PROPERTIES EXPORT_NAME core)
target_compile_features(sched-flow INTERFACE cxx_std_23)
target_link_libraries(sched-flow INTERFACE Threads::Threads)
target_sources(sched-flow
  INTERFACE
    FILE_SET HEADERS
    BASE_DIRS "${generated_include_dir}" "${PROJECT_SOURCE_DIR}/include"
    FILES
      "${generated_include_dir}/sched-flow/version.hpp"
      "${PROJECT_SOURCE_DIR}/include/sched-flow/detail/inline-senders.hpp"
      "${PROJECT_SOURCE_DIR}/include/sched-flow/detail/normalization.hpp"
      "${PROJECT_SOURCE_DIR}/include/sched-flow/detail/dependent-operations.hpp"
      "${PROJECT_SOURCE_DIR}/include/sched-flow/detail/execution-transitions.hpp"
      "${PROJECT_SOURCE_DIR}/include/sched-flow/detail/fan-in.hpp"
      "${PROJECT_SOURCE_DIR}/include/sched-flow/detail/split.hpp"
      "${PROJECT_SOURCE_DIR}/include/sched-flow/detail/static-operation-storage.hpp"
      "${PROJECT_SOURCE_DIR}/include/sched-flow/execution.hpp"
      "${PROJECT_SOURCE_DIR}/include/sched-flow/static-connect.hpp"
      "${PROJECT_SOURCE_DIR}/include/sched-flow/ext/erased.hpp"
      "${PROJECT_SOURCE_DIR}/include/sched-flow/hosted.hpp"
      "${PROJECT_SOURCE_DIR}/include/sched-flow/stop_token.hpp"
      "${PROJECT_SOURCE_DIR}/include/sched-flow/sync_wait.hpp"
)
