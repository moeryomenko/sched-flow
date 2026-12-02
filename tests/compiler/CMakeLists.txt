add_test(NAME sched-flow.compiler-validation
  COMMAND "${CMAKE_COMMAND}"
    "-Dtool=$<TARGET_FILE:sched-flow-compiler>"
    "-Dsource=${CMAKE_CURRENT_SOURCE_DIR}/consumer/recipe.cpp"
    "-Drange_source=${CMAKE_CURRENT_SOURCE_DIR}/consumer/ranges.cpp"
    "-Dmanifest=${feature_manifest}"
    "-Dscratch=${CMAKE_CURRENT_BINARY_DIR}/validation/$<CONFIG>"
    -P "${CMAKE_CURRENT_SOURCE_DIR}/validate.cmake")
set_tests_properties(sched-flow.compiler-validation PROPERTIES
  LABELS "compiler;integration" TIMEOUT 20)

get_property(compiler_multi_config GLOBAL PROPERTY GENERATOR_IS_MULTI_CONFIG)
add_test(NAME sched-flow.compiler-installed-consumer
  COMMAND "${CMAKE_COMMAND}"
    "-Dtool=$<TARGET_FILE:sched-flow-compiler>"
    "-Dproducer=${PROJECT_BINARY_DIR}"
    "-Dlibdir=${CMAKE_INSTALL_LIBDIR}"
    "-Dcompiler=${CMAKE_CXX_COMPILER}"
    "-Dctest=${CMAKE_CTEST_COMMAND}"
    "-Dgenerator=${CMAKE_GENERATOR}"
    "-Dmulti_config=${compiler_multi_config}"
    "-Dconfig=$<CONFIG>"
    "-Dscratch=${CMAKE_CURRENT_BINARY_DIR}/installed/$<CONFIG>"
    -P "${CMAKE_CURRENT_SOURCE_DIR}/installed.cmake")
set_tests_properties(sched-flow.compiler-installed-consumer PROPERTIES
  LABELS "compiler;consumer" TIMEOUT 180)
