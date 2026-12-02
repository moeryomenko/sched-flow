cmake_minimum_required(VERSION 4.4)

string(RANDOM LENGTH 16 run_id)
set(work_dir "${test_root}/installed-consumer-${run_id}")
set(prefix "${work_dir}/original prefix")
set(moved_prefix "${work_dir}/moved prefix")
set(consumer_build "${work_dir}/build")
file(MAKE_DIRECTORY "${work_dir}")

function(run)
  execute_process(COMMAND ${ARGV} COMMAND_ERROR_IS_FATAL ANY)
endfunction()

set(config_args)
set(ctest_config_args)
if(NOT config STREQUAL "")
  set(config_args --config "${config}")
  set(ctest_config_args -C "${config}")
endif()
run("${CMAKE_COMMAND}" --install "${producer_build}" --prefix "${prefix}" ${config_args})
file(RENAME "${prefix}" "${moved_prefix}")
file(COPY "${consumer_source}" DESTINATION "${work_dir}")
cmake_path(GET consumer_source FILENAME consumer_directory)
if(DEFINED hosted_test_source AND DEFINED hosted_example_source)
  file(COPY_FILE "${hosted_test_source}" "${work_dir}/consumer/hosted-tests.cpp")
  file(COPY_FILE "${hosted_example_source}" "${work_dir}/consumer/hosted-example.cpp")
endif()

set(try_schedule_arg)
if(DEFINED expect_try_schedule)
  file(COPY "${try_schedule_test_source}" DESTINATION "${work_dir}/consumer")
  file(COPY_FILE "${try_schedule_audit_script}" "${work_dir}/consumer/try_schedule/audit.cmake")
  set(try_schedule_arg "-Dexpect_try_schedule=${expect_try_schedule}")
endif()

set(linux_uring_arg)
if(DEFINED expect_linux_uring)
  set(linux_uring_arg "-Dexpect_linux_uring=${expect_linux_uring}")
endif()

set(bulk_arg)
if(DEFINED expect_bulk)
  set(bulk_arg "-Dexpect_bulk=${expect_bulk}")
endif()

set(runtime_arg)
if(DEFINED expect_runtime)
  set(runtime_arg "-Dexpect_runtime=${expect_runtime}")
endif()

set(named_uring_arg)
if(DEFINED consumer_named_uring)
  set(named_uring_arg "-Dnamed_uring=${consumer_named_uring}")
  if(consumer_named_uring)
    list(APPEND named_uring_arg "-Dnamed_uring_fixture=${CMAKE_CURRENT_LIST_DIR}/UringBaseline.cmake")
  endif()
endif()

set(generator_args -G "${generator}")
if(generator_platform)
  list(APPEND generator_args -A "${generator_platform}")
endif()
if(generator_toolset)
  list(APPEND generator_args -T "${generator_toolset}")
endif()

if(multi_config)
  set(consumer_config_arg "-DCMAKE_CONFIGURATION_TYPES=${config}")
else()
  set(consumer_config_arg "-DCMAKE_BUILD_TYPE=${config}")
endif()
run("${CMAKE_COMMAND}" -S "${work_dir}/${consumer_directory}" -B "${consumer_build}"
  ${generator_args}
  "-DCMAKE_CXX_COMPILER=${compiler}"
  "${consumer_config_arg}"
  "-DCMAKE_PREFIX_PATH=${moved_prefix}"
  "-Dproducer_libdir=${producer_libdir}"
  ${bulk_arg}
  ${runtime_arg}
  ${linux_uring_arg}
  ${named_uring_arg}
  ${try_schedule_arg}
)
set(build_parallel_args)
if(DEFINED consumer_parallel)
  set(build_parallel_args --parallel "${consumer_parallel}")
endif()
run("${CMAKE_COMMAND}" --build "${consumer_build}" ${config_args} ${build_parallel_args})
set(ctest_verbose_args)
if(consumer_verbose)
  set(ctest_verbose_args --verbose)
endif()
run("${ctest}" --test-dir "${consumer_build}" ${ctest_config_args}
  ${ctest_verbose_args} --output-on-failure --no-tests=error)
file(REMOVE_RECURSE "${work_dir}")
