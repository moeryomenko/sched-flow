set(generated_include_dir "${PROJECT_BINARY_DIR}/include")
configure_file(
  "${PROJECT_SOURCE_DIR}/cmake/version.hpp.in"
  "${generated_include_dir}/sched-flow/version.hpp"
  @ONLY
)

add_library(sched-flow INTERFACE)
add_library(sched_flow::core ALIAS sched-flow)
set_target_properties(sched-flow PROPERTIES EXPORT_NAME core)
target_compile_features(sched-flow INTERFACE cxx_std_23)
target_sources(sched-flow
  INTERFACE
    FILE_SET HEADERS
    BASE_DIRS "${generated_include_dir}"
    FILES "${generated_include_dir}/sched-flow/version.hpp"
)
