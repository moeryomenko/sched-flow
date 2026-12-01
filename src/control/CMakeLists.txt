add_library(sched-flow-operation-control INTERFACE)
target_compile_features(sched-flow-operation-control INTERFACE cxx_std_23)
target_link_libraries(sched-flow-operation-control INTERFACE sched_flow::core)
target_include_directories(sched-flow-operation-control INTERFACE
  "${CMAKE_CURRENT_SOURCE_DIR}"
)
