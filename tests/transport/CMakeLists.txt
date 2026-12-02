add_executable(sched-flow-transport-test consumer/main.cpp)
target_link_libraries(sched-flow-transport-test PRIVATE sched_flow::transport)
include(consumer/test.cmake)
add_transport_test(sched-flow.transport sched-flow-transport-test)

get_property(transport_multi_config GLOBAL PROPERTY GENERATOR_IS_MULTI_CONFIG)
add_test(NAME sched-flow.transport-installed-consumer
  COMMAND "${CMAKE_COMMAND}"
    "-Dproducer_build=${PROJECT_BINARY_DIR}"
    "-Dproducer_libdir=${CMAKE_INSTALL_LIBDIR}"
    "-Dconsumer_source=${CMAKE_CURRENT_SOURCE_DIR}/consumer"
    "-Dtest_root=${CMAKE_CURRENT_BINARY_DIR}"
    "-Dgenerator=${CMAKE_GENERATOR}"
    "-Dgenerator_platform=${CMAKE_GENERATOR_PLATFORM}"
    "-Dgenerator_toolset=${CMAKE_GENERATOR_TOOLSET}"
    "-Dmulti_config=${transport_multi_config}"
    "-Dcompiler=${CMAKE_CXX_COMPILER}"
    "-Dconfig=$<CONFIG>"
    "-Dctest=${CMAKE_CTEST_COMMAND}"
    -P "${CMAKE_CURRENT_SOURCE_DIR}/../installed-consumer.cmake"
)
set_tests_properties(sched-flow.transport-installed-consumer
  PROPERTIES LABELS consumer TIMEOUT 180)
