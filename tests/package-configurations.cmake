cmake_minimum_required(VERSION 4.4)

string(RANDOM LENGTH 16 run_id)
set(work_dir "${test_root}/package-configurations-${run_id}")
set(configure_args -S "${project_source}" "-DCMAKE_CXX_COMPILER=${compiler}")

function(expect_rejected name generator feature configuration)
  execute_process(
    COMMAND "${CMAKE_COMMAND}" ${configure_args} -B "${work_dir}/${name}"
      -G "${generator}" -DBUILD_TESTING=OFF ${ARGN}
    RESULT_VARIABLE result OUTPUT_VARIABLE stdout ERROR_VARIABLE stderr
  )
  string(TOLOWER "${stderr}" compiler_output)
  if(result EQUAL 0 OR NOT stderr MATCHES "sched-flow requires C\\+\\+23" OR
     NOT stderr MATCHES "build configuration '${configuration}'" OR
     NOT compiler_output MATCHES "${feature} must be enabled")
    message(FATAL_ERROR
      "${name}: expected rejection of '${configuration}' for disabled ${feature}:\n"
      "${stdout}${stderr}")
  endif()
endfunction()

foreach(feature IN ITEMS exceptions rtti)
  expect_rejected("release-${feature}" Ninja "${feature}" Release
    -DCMAKE_BUILD_TYPE=Release "-DCMAKE_CXX_FLAGS_RELEASE=-fno-${feature}")
  expect_rejected("multi-release-${feature}" "Ninja Multi-Config" "${feature}" Release
    -DCMAKE_TRY_COMPILE_CONFIGURATION=Debug "-DCMAKE_CXX_FLAGS_RELEASE=-fno-${feature}")
  expect_rejected("global-${feature}" Ninja "${feature}" "<none>"
    -DCMAKE_BUILD_TYPE= "-DCMAKE_CXX_FLAGS=-fno-${feature}")
endforeach()
expect_rejected("multi-custom-rtti" "Ninja Multi-Config" rtti Ship
  -DCMAKE_CONFIGURATION_TYPES=Ship -DCMAKE_CXX_FLAGS_SHIP=-fno-rtti)

# Unused configuration flags must not affect a build with no build type.
set(custom_build "${work_dir}/custom-layout")
execute_process(
  COMMAND "${CMAKE_COMMAND}" ${configure_args} -B "${custom_build}" -G Ninja
    -DBUILD_TESTING=ON -DSCHED_FLOW_ENABLE_BULK=OFF
    -DCMAKE_BUILD_TYPE= -DCMAKE_TRY_COMPILE_CONFIGURATION=Release
    "-DCMAKE_CXX_FLAGS_DEBUG=-fno-rtti -fno-exceptions"
    "-DCMAKE_CXX_FLAGS_RELEASE=-fno-rtti -fno-exceptions"
    -DCMAKE_INSTALL_LIBDIR=nonstandard/libs
  COMMAND_ERROR_IS_FATAL ANY
)
execute_process(COMMAND "${CMAKE_COMMAND}" --build "${custom_build}" COMMAND_ERROR_IS_FATAL ANY)
execute_process(
  COMMAND "${ctest}" --test-dir "${custom_build}" --no-tests=error
    -R "^sched-flow[.]installed-consumer$" --output-on-failure
  COMMAND_ERROR_IS_FATAL ANY
)
file(REMOVE_RECURSE "${work_dir}")
