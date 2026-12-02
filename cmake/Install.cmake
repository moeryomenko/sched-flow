include(CMakePackageConfigHelpers)

if(IS_ABSOLUTE "${CMAKE_INSTALL_INCLUDEDIR}" OR IS_ABSOLUTE "${CMAKE_INSTALL_LIBDIR}")
  message(FATAL_ERROR
    "The relocatable sched-flow package requires relative include and library install directories.")
endif()

set(package_dir "${CMAKE_INSTALL_LIBDIR}/cmake/sched-flow")
set(package_build_dir "${PROJECT_BINARY_DIR}/package")

set(bulk_available FALSE)
set(bulk_module "")
set(bulk_header "")
set(bulk_details "")
if(SCHED_FLOW_ENABLE_BULK)
  set(bulk_available TRUE)
  set(bulk_module [=[, "BULK"]=])
  set(bulk_header [=[, "sched-flow/ext/bulk.hpp"]=])
  set(bulk_details [=[,
    "BULK": {
      "facilities": ["bulk", "bulk_chunked", "bulk_unchunked"],
      "policies": ["seq", "unseq", "par", "par_unseq"],
      "exceptions_disabled_forms": ["bulk", "bulk_chunked", "bulk_unchunked"],
      "static_binding": "checked_static_connection",
      "caller_backed": true,
      "execution": "serial fallback on predecessor completion",
      "max_live_chunks": 1,
      "max_chunk_elements": 256
    }]=])
endif()

set(linux_uring_available FALSE)
set(linux_uring_target "")
set(linux_uring_headers "")
set(linux_liburing_manifest null)
set(runtime_target "")
set(runtime_header "")
set(runtime_details "")
set(transport_available FALSE)
set(transport_target "")
set(transport_header "")
set(transport_details "")
if(TARGET sched-flow-transport)
  set(transport_available TRUE)
  set(transport_target [=[, "sched_flow::transport"]=])
  set(transport_header [=[, "sched-flow/transport.hpp"]=])
  string(CONCAT transport_details
    ",\n    \"TRANSPORT\": {\n"
    "      \"facilities\": [\"resolve\", \"initiate\", \"listen\", \"accept\", \"framed_messages\"],\n"
    "      \"openssl\": \"${SCHED_FLOW_TRANSPORT_OPENSSL_VERSION}\",\n"
    "      \"c_ares\": \"${SCHED_FLOW_TRANSPORT_CARES_VERSION}\",\n"
    "      \"authenticated_tls_default\": true,\n"
    "      \"early_data\": false,\n"
    "      \"rendezvous\": false\n"
    "    }")
endif()
if(TARGET sched-flow-linux-uring)
  set(linux_uring_available TRUE)
  set(linux_uring_target [=[, "sched_flow::linux_uring"]=])
  set(linux_uring_headers [=[, "sched-flow/files.hpp", "sched-flow/linux_uring.hpp", "sched-flow/linux_uring/net.hpp"]=])
  set(tested_uring_tuples "[]")
  set(qualified_polling_profiles "[]")
  set(tested_polling_fixtures "[]")
  if(SCHED_FLOW_LIBURING_VERSION STREQUAL uring_baseline_liburing AND
     CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|amd64|AMD64)$")
    string(CONCAT qualified_polling_profiles
      "[{\"ring\": \"normal\", \"wait_completions\": 1}, "
      "{\"ring\": \"SQPOLL\", \"requested_idle_ms\": 1, \"wait_completions\": 1}, "
      "{\"io_wq\": {\"bounded\": 2, \"unbounded\": 1}, "
      "\"rings\": [\"normal\", \"SQPOLL\"]}]")
    # A4 functional evidence applies to this guest storage path.
    string(CONCAT tested_polling_fixtures
      "[{\"ring\": \"IOPOLL\", \"companion\": \"normal\", "
      "\"activation\": \"explicit_exact_tuple_development_probe\", "
      "\"architecture\": \"${uring_baseline_machine}\", "
      "\"kernel_release\": \"${uring_baseline_release}\", "
      "\"kernel_build\": \"${uring_baseline_build}\", "
      "\"liburing_version\": \"${uring_baseline_liburing}\", "
      "\"vm\": {\"qemu_version\": \"11.1.4\", \"machine\": \"q35\", "
      "\"acceleration\": \"KVM\", \"cpu\": \"host\", \"vcpus\": 2, "
      "\"memory_mib\": 512}, "
      "\"storage\": {\"device\": \"QEMU NVMe\", \"driver\": \"nvme\", "
      "\"max_ioqpairs\": 8, \"poll_queues\": 1, \"filesystem\": \"ext4\", "
      "\"image_mib\": 128}, "
      "\"minimum_wait_completions\": [1, 4], \"batched_wait_us\": 100, "
      "\"optional_io_wq\": {\"bounded\": 2, \"unbounded\": 1}}]")
    # Observed by the named native ring test on the A3 tuple. These are
    # qualification results, not a substitute for runtime probing.
    string(CONCAT tested_uring_tuples
      "[{\"architecture\": \"${uring_baseline_machine}\", "
      "\"kernel_release\": \"${uring_baseline_release}\", "
      "\"kernel_build\": \"${uring_baseline_build}\", "
      "\"liburing_version\": \"${uring_baseline_liburing}\", "
      "\"setup_flags\": \"0x13040\", \"features\": \"0x3ffff\", "
      "\"supported_opcodes\": [\"READ\", \"WRITE\", \"CLOSE\", \"FSYNC\", "
      "\"SEND\", \"RECV\", \"CONNECT\", \"ACCEPT\", \"POLL_ADD\", "
      "\"ASYNC_CANCEL\", \"SENDMSG\", \"RECVMSG\", \"SHUTDOWN\"], "
      "\"enabled_optional_profiles\": [], "
      "\"tested_optional_profiles\": {"
      "\"fixed_files\": {\"activation\": \"explicit\", \"resource_tags\": true}, "
      "\"fixed_buffers\": {\"activation\": \"explicit\", \"resource_tags\": true, "
      "\"supported_opcodes\": [\"READ_FIXED\", \"WRITE_FIXED\"]}, "
      "\"direct_accept\": {\"activation\": \"explicit\", "
      "\"supported_opcodes\": [\"FIXED_FD_INSTALL\"], "
      "\"observed_success_flags\": [\"MORE\", \"SOCK_NONEMPTY\"]}, "
      "\"clone_buffers\": {\"activation\": \"explicit\", \"mode\": \"whole_table\", "
      "\"empty_destination\": true, \"shared_address_space\": true, "
      "\"max_destinations_per_source\": 1, "
      "\"supported_opcodes\": [\"READ_FIXED\", \"WRITE_FIXED\"]}}}]")
  endif()
  string(CONCAT linux_liburing_manifest
    "{\"interface_baseline\": \"${uring_baseline_name}\", "
    "\"build_version_pin\": \"${SCHED_FLOW_LIBURING_VERSION}\", "
    "\"tested_exact_baseline_tuples\": ${tested_uring_tuples}, "
    "\"installed_provider\": true, "
    "\"facilities\": [\"FILE\", \"NET\", \"STREAM\"], "
    "\"direct_accept\": {\"default\": \"disabled\", "
    "\"activation\": \"explicit_exact_tuple_with_live_probe\", "
    "\"slots\": 2, \"peer_metadata\": \"absent\", "
    "\"required_additional_opcodes\": [\"FIXED_FD_INSTALL\"]}, "
    "\"receive_stream_profiles\": {\"default\": \"one_shot\", "
    "\"optional_selection\": \"explicit_development_probe\", "
    "\"certified_optional_profiles\": []}, "
    "\"bundle_profiles\": {\"default\": \"disabled\", "
    "\"optional_selection\": [\"explicit_development_probe\", \"named_qualification_probe\"], "
    "\"receive_groups\": 8, \"receive_entries_per_group\": 2, "
    "\"send_batches_per_context\": 1, \"send_entries_per_batch\": 4, "
    "\"extra_cqes\": 3, \"named_send_physical_entries\": 512, "
    "\"named_send_segments_per_lease\": 128, \"named_extra_cqes\": 511, "
    "\"certified_optional_profiles\": []}, "
    "\"development_probe\": \"explicit\", "
     "\"development_polling_options\": [\"SQPOLL\", \"IOPOLL\", \"minimum-wait\", \"io-wq-limits\"], "
     "\"separate_file_batch_issuer\": {\"default\": \"disabled\", "
     "\"activation\": \"explicit_with_minimum_wait\", "
     "\"entry_points\": [\"exact_tuple_start_polling\", \"development_probe\"], "
     "\"setup\": \"normal\", \"completion_count_range\": [2, 8], "
     "\"max_minimum_wait_us\": 1000, "
     "\"helper_threads\": 1, \"extra_rings\": 1, \"extra_eventfds\": 1, "
     "\"helper_sq_entries\": 32, \"helper_cq_entries\": 64, "
     "\"bridge_entries_per_direction\": 64, "
     "\"compatible_with_sqpoll_iopoll_or_io_wq_overrides\": false, "
     "\"cancellation_dispatch\": \"next_data_turn\", "
     "\"release_performance_qualified\": false}, "
    "\"qualified_polling_profiles\": ${qualified_polling_profiles}, "
    "\"tested_polling_fixtures\": ${tested_polling_fixtures}}"
  )
endif()
if(TARGET sched-flow-runtime)
  set(runtime_target [=[, "sched_flow::runtime"]=])
  set(runtime_header [=[, "sched-flow/runtime.hpp"]=])
  set(runtime_details [=[,
    "RT": {
      "facilities": ["managed_flow", "managed_file_affine", "schedule", "schedule_at",
                     "request_shutdown", "when_quiescent", "join"],
      "agent_modes": ["caller-driven", "runtime-owned"],
      "caller_backed": true,
      "exceptions_disabled_forms": true,
      "limits": {"managed_flows": 1, "flow_nodes": 16, "flow_edges": 64,
                 "flow_accesses": 64, "flow_resources": 16,
                 "io_shards": 1, "cpu_workers": 1, "owned_files": 2}
    }]=])
endif()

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
set(native_vector false)
set(vector_variants "[]")
set(vector_kernels "[]")
set(vector_requirements "[]")
set(vector_topology null)
set(vector_numeric null)
if(TARGET sched-flow-kernel-avx2)
  set(native_vector true)
  set(vector_variants "[\"avx2\", \"avx2_fma\", \"avx512f\"]")
  set(vector_kernels "[\"affine_f32\", \"probe_u32\"]")
  set(vector_requirements
    "[\"avx2: XCR0.XMM+YMM\", \"avx2_fma: AVX2 + FMA\", \"avx512f: AVX2 + FMA + AVX512F + XCR0.opmask+ZMM\"]")
  set(vector_topology "\"opt-in vector placement: one pinned worker per selected physical core\"")
  set(vector_numeric "\"explicit split or fused affine with scoped MXCSR\"")
endif()

set(install_targets sched-flow sched-flow-memory sched-flow-flow sched-flow-io
                     sched-flow-hosted sched-flow-extensions)
set(try_schedule_profile "")
set(try_schedule_provider "")
set(try_schedule_target "")
set(try_schedule_header "")
set(try_schedule_details "")
set(compiler_assistance "null")
if(TARGET sched-flow-compiler)
  set(compiler_assistance [=[{"frontend": "Clang LibTooling 23.1.5", "annotation_schema": 2, "evidence_level": "compiler_local", "installed": false}]=])
endif()
if(SCHED_FLOW_ENABLE_TRY_SCHEDULE)
  list(APPEND install_targets sched-flow-try-schedule)
  set(try_schedule_profile "\"TRY-SCHEDULE\"")
  set(try_schedule_provider "\"linux_x86_64_signal_slot\"")
  set(try_schedule_target [=[, "sched_flow::try_schedule"]=])
  set(try_schedule_header [=[, "sched-flow/try_schedule.hpp"]=])
  set(try_schedule_details [=[,
    "TRY-SCHEDULE": {
      "scheduler": "signal_scheduler",
      "receiver": "signal_schedule_receiver",
      "stop_token": "never_stop_token",
      "capacity_per_slot": 1,
      "completion": "inline",
      "configuration": "native Linux x86-64 Release, static provider, audited start",
      "libc": "glibc 2.44",
      "standard_library": "libstdc++ 16 (20260810)"
    }]=])
endif()
if(SCHED_FLOW_ENABLE_TRY_SCHEDULE)
  # Publish the opt-in manifest only after the provider's machine-code audit.
  set(selected_manifest "${package_build_dir}/features-selected.json")
  configure_file("${CMAKE_CURRENT_LIST_DIR}/features.json.in" "${selected_manifest}" @ONLY)
  set(try_schedule_audit "${PROJECT_SOURCE_DIR}/src/try_schedule/audit.cmake")
  add_custom_command(OUTPUT "${feature_manifest}"
    COMMAND "${CMAKE_COMMAND}" -E rm -f "${feature_manifest}"
    COMMAND "${CMAKE_COMMAND}"
      "-Dobjdump=${SCHED_FLOW_TRY_OBJDUMP}" "-Dartifact=$<TARGET_FILE:sched-flow-try-schedule>"
      -P "${try_schedule_audit}"
    COMMAND "${CMAKE_COMMAND}" -E copy "${selected_manifest}" "${feature_manifest}"
    DEPENDS sched-flow-try-schedule "${try_schedule_audit_stamp}" "${selected_manifest}"
    VERBATIM
  )
  add_custom_target(sched-flow-try-schedule-manifest ALL DEPENDS "${feature_manifest}")
  install(CODE "
    string(TOLOWER \"\${CMAKE_INSTALL_CONFIG_NAME}\" try_schedule_install_config)
    if(NOT try_schedule_install_config STREQUAL \"release\")
      message(FATAL_ERROR \"TRY-SCHEDULE requires a Release install; requested '\${CMAKE_INSTALL_CONFIG_NAME}'.\")
    endif()
    execute_process(COMMAND \"${CMAKE_COMMAND}\" -E compare_files
      \"${selected_manifest}\" \"${feature_manifest}\" RESULT_VARIABLE manifest_check)
    if(NOT manifest_check STREQUAL \"0\")
      message(FATAL_ERROR \"TRY-SCHEDULE has no audited feature manifest for this configuration. Build before installing.\")
    endif()
    foreach(artifact IN ITEMS
        \"$<TARGET_OBJECTS:sched-flow-try-schedule-start>\"
        \"$<TARGET_FILE:sched-flow-try-schedule>\")
      execute_process(COMMAND \"${CMAKE_COMMAND}\"
        \"-Dobjdump=${SCHED_FLOW_TRY_OBJDUMP}\" \"-Dartifact=\${artifact}\"
        -P \"${try_schedule_audit}\" RESULT_VARIABLE audit_result)
      if(NOT audit_result STREQUAL \"0\")
        file(REMOVE \"${feature_manifest}\")
        message(FATAL_ERROR \"TRY-SCHEDULE install requires an audited provider.\")
      endif()
    endforeach()
  ")
else()
  configure_file("${CMAKE_CURRENT_LIST_DIR}/features.json.in" "${feature_manifest}" @ONLY)
endif()
configure_file("${CMAKE_CURRENT_LIST_DIR}/toolchain.json.in" "${package_build_dir}/toolchain.json" @ONLY)

install(
  TARGETS ${install_targets}
  EXPORT sched-flow-targets
  ARCHIVE DESTINATION "${CMAKE_INSTALL_LIBDIR}"
  FILE_SET HEADERS DESTINATION "${CMAKE_INSTALL_INCLUDEDIR}"
)
install(
  EXPORT sched-flow-targets
  NAMESPACE sched_flow::
  DESTINATION "${package_dir}"
)
if(linux_uring_available)
  set(native_targets sched-flow-linux-uring)
  if(TARGET sched-flow-runtime)
    list(APPEND native_targets sched-flow-runtime)
  endif()
  install(
    TARGETS ${native_targets}
    EXPORT sched-flow-linux-uring-targets
    ARCHIVE DESTINATION "${CMAKE_INSTALL_LIBDIR}"
    FILE_SET HEADERS DESTINATION "${CMAKE_INSTALL_INCLUDEDIR}"
  )
  install(
    EXPORT sched-flow-linux-uring-targets
    NAMESPACE sched_flow::
    DESTINATION "${package_dir}"
  )
endif()
if(transport_available)
  install(
    TARGETS sched-flow-transport
    EXPORT sched-flow-transport-targets
    ARCHIVE DESTINATION "${CMAKE_INSTALL_LIBDIR}"
    FILE_SET HEADERS DESTINATION "${CMAKE_INSTALL_INCLUDEDIR}"
  )
  install(
    EXPORT sched-flow-transport-targets
    NAMESPACE sched_flow::
    DESTINATION "${package_dir}"
  )
endif()
install(
  FILES
    "${package_build_dir}/sched-flow-config.cmake"
    "${package_build_dir}/sched-flow-config-version.cmake"
    "${feature_manifest}"
    "${package_build_dir}/toolchain.json"
  DESTINATION "${package_dir}"
)
