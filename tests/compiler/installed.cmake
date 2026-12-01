cmake_minimum_required(VERSION 4.4)

string(RANDOM LENGTH 16 run_id)
set(work "${scratch}/${run_id}")
set(prefix "${work}/original prefix")
set(relocated "${work}/relocated prefix")
set(config_args)
set(ctest_config_args)
if(NOT config STREQUAL "")
  set(config_args --config "${config}")
  set(ctest_config_args -C "${config}")
endif()
if(multi_config)
  set(consumer_config "-DCMAKE_CONFIGURATION_TYPES=${config}")
else()
  set(consumer_config "-DCMAKE_BUILD_TYPE=${config}")
endif()

execute_process(COMMAND "${CMAKE_COMMAND}" --install "${producer}"
  --prefix "${prefix}" ${config_args} COMMAND_ERROR_IS_FATAL ANY)
file(RENAME "${prefix}" "${relocated}")
execute_process(COMMAND "${CMAKE_COMMAND}" -S "${CMAKE_CURRENT_LIST_DIR}/consumer"
  -B "${work}/build" -G "${generator}"
  "-DCMAKE_CXX_COMPILER=${compiler}" "${consumer_config}"
  "-DCMAKE_PREFIX_PATH=${relocated}" "-Dlibdir=${libdir}" "-Drecipe_tool=${tool}"
  COMMAND_ERROR_IS_FATAL ANY)
execute_process(COMMAND "${CMAKE_COMMAND}" --build "${work}/build"
  ${config_args} COMMAND_ERROR_IS_FATAL ANY)
execute_process(COMMAND "${ctest}" --test-dir "${work}/build" ${ctest_config_args}
  --output-on-failure --no-tests=error COMMAND_ERROR_IS_FATAL ANY)
file(REMOVE_RECURSE "${work}")
