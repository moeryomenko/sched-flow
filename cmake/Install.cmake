include(CMakePackageConfigHelpers)

if(IS_ABSOLUTE "${CMAKE_INSTALL_INCLUDEDIR}" OR IS_ABSOLUTE "${CMAKE_INSTALL_LIBDIR}")
  message(FATAL_ERROR
    "The relocatable sched-flow package requires relative include and library install directories.")
endif()

set(package_dir "${CMAKE_INSTALL_LIBDIR}/cmake/sched-flow")
set(package_build_dir "${PROJECT_BINARY_DIR}/package")

configure_package_config_file(
  "${CMAKE_CURRENT_LIST_DIR}/sched-flow-config.cmake.in"
  "${package_build_dir}/sched-flow-config.cmake"
  INSTALL_DESTINATION "${package_dir}"
  NO_SET_AND_CHECK_MACRO
)
write_basic_package_version_file(
  "${package_build_dir}/sched-flow-config-version.cmake"
  VERSION "${PROJECT_VERSION}"
  COMPATIBILITY SemanticVersion
)
set(arena_linux_support false)
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
  set(arena_linux_support true)
endif()
set(linux_liburing_manifest null)
if(TARGET sched-flow-linux-uring)
  string(CONCAT linux_liburing_manifest
    "{\"interface_baseline\": \"Linux 6.12\", "
    "\"build_version_pin\": \"${SCHED_FLOW_LIBURING_VERSION}\", "
    "\"tested_exact_baseline_tuples\": [], "
    "\"installed_provider\": false}"
  )
endif()
foreach(manifest IN ITEMS features toolchain)
  configure_file(
    "${CMAKE_CURRENT_LIST_DIR}/${manifest}.json.in"
    "${package_build_dir}/${manifest}.json"
    @ONLY
  )
endforeach()

install(
  TARGETS sched-flow sched-flow-memory sched-flow-flow sched-flow-io
          sched-flow-hosted
  EXPORT sched-flow-targets
  ARCHIVE DESTINATION "${CMAKE_INSTALL_LIBDIR}"
  FILE_SET HEADERS DESTINATION "${CMAKE_INSTALL_INCLUDEDIR}"
)
install(
  EXPORT sched-flow-targets
  NAMESPACE sched_flow::
  DESTINATION "${package_dir}"
)
install(
  FILES
    "${package_build_dir}/sched-flow-config.cmake"
    "${package_build_dir}/sched-flow-config-version.cmake"
    "${package_build_dir}/features.json"
    "${package_build_dir}/toolchain.json"
  DESTINATION "${package_dir}"
)
