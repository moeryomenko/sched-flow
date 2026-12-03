cmake_minimum_required(VERSION 4.4)
project(sched-flow-consumer LANGUAGES CXX)

if(DEFINED producer_libdir)
  # Verify ordinary installs through prefix discovery. For a custom layout,
  # use the documented config directory inside the moved prefix.
  set(prefix_search_libdirs lib share "lib/${CMAKE_LIBRARY_ARCHITECTURE}")
  get_property(search_lib64 GLOBAL PROPERTY FIND_LIBRARY_USE_LIB64_PATHS)
  if(search_lib64 AND CMAKE_SIZEOF_VOID_P EQUAL 8)
    list(APPEND prefix_search_libdirs lib64)
  endif()
  list(TRANSFORM prefix_search_libdirs APPEND "/cmake/sched-flow" OUTPUT_VARIABLE prefix_search_dirs)
  cmake_path(APPEND producer_libdir cmake sched-flow OUTPUT_VARIABLE expected_package_dir)
  cmake_path(NORMAL_PATH expected_package_dir)
  if(NOT expected_package_dir IN_LIST prefix_search_dirs)
    set(sched-flow_DIR "${CMAKE_PREFIX_PATH}/${expected_package_dir}")
  endif()
endif()
find_package(sched-flow CONFIG REQUIRED COMPONENTS cpu)
set(package_components hosted extensions io)
if(expect_try_schedule)
  list(APPEND package_components try_schedule)
endif()
if(expect_bulk)
  list(APPEND package_components bulk)
endif()
find_package(sched-flow CONFIG REQUIRED COMPONENTS ${package_components})

set(prefix "${CMAKE_PREFIX_PATH}")
set(package_dir "${sched-flow_DIR}")
cmake_path(IS_PREFIX prefix "${package_dir}" NORMALIZE relocated)
if(NOT relocated)
  message(FATAL_ERROR "Resolved package outside moved prefix: ${package_dir}")
endif()

get_target_property(compile_features sched_flow::core INTERFACE_COMPILE_FEATURES)
get_target_property(compile_options sched_flow::core INTERFACE_COMPILE_OPTIONS)
get_target_property(link_libraries sched_flow::core INTERFACE_LINK_LIBRARIES)
get_target_property(include_dirs sched_flow::core INTERFACE_INCLUDE_DIRECTORIES)
get_target_property(header_dirs sched_flow::core HEADER_DIRS)
cmake_path(IS_PREFIX prefix "${header_dirs}" NORMALIZE relocated_headers)
if(NOT "cxx_std_23" IN_LIST compile_features OR compile_options OR
   NOT link_libraries STREQUAL "Threads::Threads" OR
   NOT include_dirs OR NOT relocated_headers)
  message(FATAL_ERROR "Unexpected installed target usage requirements")
endif()

file(READ "${sched-flow_FEATURE_MANIFEST}" features)
file(READ "${sched-flow_TOOLCHAIN_MANIFEST}" toolchain)
string(JSON library_version GET "${features}" library_version)
string(JSON status GET "${features}" implementation_status)
string(JSON profile_revision GET "${features}" profile_revision)
string(JSON profile_count LENGTH "${features}" enabled_profiles)
string(JSON static_profile GET "${features}" enabled_profiles 0)
string(JSON module_count LENGTH "${features}" enabled_modules)
string(JSON stop_module GET "${features}" enabled_modules 0)
string(JSON queue_module GET "${features}" enabled_modules 1)
string(JSON queue_backed GET "${features}" queue caller_backed)
string(JSON cleanup_module GET "${features}" enabled_modules 2)
string(JSON cleanup_facilities GET "${features}" partial_modules CLEANUP facilities)
string(JSON cleanup_static GET "${features}" partial_modules CLEANUP static_forms)
string(JSON public_headers GET "${features}" public_headers)
string(JSON target_names GET "${features}" targets)
get_target_property(extension_links sched_flow::extensions INTERFACE_LINK_LIBRARIES)
if(NOT target_names MATCHES "\"sched_flow::extensions\"" OR
   NOT extension_links STREQUAL "sched_flow::core")
  message(FATAL_ERROR "Unexpected installed extensions target")
endif()
foreach(facility IN ITEMS write_env unstoppable finally finally_always with_resource)
  if(NOT cleanup_facilities MATCHES "\"${facility}\"" OR
     NOT cleanup_static MATCHES "\"${facility}\"")
    message(FATAL_ERROR "Missing CLEANUP facility or STATIC form: ${facility}")
  endif()
endforeach()
string(JSON stop_correction GET "${features}" correction_ids 0)
string(JSON stop_header GET "${features}" public_headers 2)
string(JSON execution_header GET "${features}" public_headers 3)
string(JSON execution_facilities GET "${features}" partial_modules execution facilities)
string(JSON execution_leaf GET "${execution_facilities}" 0)
string(JSON execution_domains GET "${execution_facilities}" 1)
string(JSON execution_queries GET "${execution_facilities}" 2)
string(JSON execution_signatures GET "${execution_facilities}" 3)
string(JSON execution_profile_basis GET "${features}" partial_modules execution profile_basis)
string(JSON execution_amendment GET "${features}" partial_modules execution profile_amendment_ids 0)
string(JSON execution_typed_discovery GET "${features}" partial_modules execution profile_amendment_ids 1)
string(JSON read_env_correction GET "${features}" correction_ids 3)
string(JSON inline_static_forms GET "${features}" partial_modules execution static_forms)
set(expected_inline_facilities just just_error just_stopped read_env then upon_error upon_stopped sender_adaptor_closure)
set(facility_index 4)
set(static_index 0)
foreach(expected IN LISTS expected_inline_facilities)
  string(JSON facility GET "${execution_facilities}" "${facility_index}")
  string(JSON static_form GET "${inline_static_forms}" "${static_index}")
  if(NOT facility STREQUAL expected OR NOT static_form STREQUAL expected)
    message(FATAL_ERROR "Missing inline sender facility or STATIC form: ${expected}")
  endif()
  math(EXPR facility_index "${facility_index} + 1")
  math(EXPR static_index "${static_index} + 1")
endforeach()
string(JSON hosted_header GET "${features}" public_headers 5)
string(JSON loop_stop_correction GET "${features}" correction_ids 1)
string(JSON loop_finish_correction GET "${features}" correction_ids 2)
string(JSON hosted_manual_clock GET "${features}" partial_modules HOSTED manual_clock)
string(JSON hosted_static_loop GET "${features}" partial_modules HOSTED static_forms 2)
string(JSON erased_header GET "${features}" public_headers 8)
string(JSON erased_caller_backed GET "${features}" partial_modules ERASED caller_backed)
string(JSON erased_no_exceptions GET "${features}" partial_modules ERASED exceptions_disabled_forms 0)
string(JSON hosted_fixed_pool GET "${features}" partial_modules HOSTED facilities 3)
string(JSON hosted_fixed_mode GET "${features}" partial_modules HOSTED agent_modes 1)
string(JSON provider_count LENGTH "${features}" providers)
string(JSON compiler_id GET "${toolchain}" compiler id)
string(JSON compiler_version GET "${toolchain}" compiler version)
string(JSON all_configurations GET "${toolchain}" producer_probe all_build_configurations)
string(JSON std_expected GET "${toolchain}" producer_probe std_expected)
set(expected_module_count 3)
if(expect_bulk)
  math(EXPR expected_module_count "${expected_module_count} + 1")
endif()
if(NOT library_version STREQUAL sched-flow_VERSION OR
   NOT status STREQUAL "partial-implementation" OR
   NOT profile_revision STREQUAL "1.1" OR NOT static_profile STREQUAL "STATIC" OR
   NOT module_count EQUAL expected_module_count OR NOT stop_module STREQUAL "stop" OR
   NOT queue_module STREQUAL "QUEUE" OR NOT queue_backed OR
   NOT cleanup_module STREQUAL "CLEANUP" OR
   NOT public_headers MATCHES "\"sched-flow/ext/queue.hpp\"" OR
   NOT public_headers MATCHES "\"sched-flow/ext/cleanup.hpp\"" OR
   NOT stop_correction STREQUAL "ERR-C02" OR NOT stop_header STREQUAL "sched-flow/stop_token.hpp" OR
   NOT execution_header STREQUAL "sched-flow/execution.hpp" OR
   NOT execution_leaf STREQUAL "leaf_protocol" OR
   NOT execution_domains STREQUAL "domains" OR
   NOT execution_queries STREQUAL "environment_queries" OR
   NOT execution_signatures STREQUAL "completion_signature_transforms" OR
   NOT execution_profile_basis STREQUAL "R10-NC23" OR
   NOT execution_amendment STREQUAL "A1" OR
   NOT execution_typed_discovery STREQUAL "A2" OR
   NOT read_env_correction STREQUAL "ERR-C01" OR
   NOT hosted_header STREQUAL "sched-flow/hosted.hpp" OR
   NOT loop_stop_correction STREQUAL "ERR-C03" OR
   NOT loop_finish_correction STREQUAL "ERR-C04" OR
   NOT hosted_manual_clock STREQUAL "explicit" OR
   NOT hosted_static_loop STREQUAL "run_loop.get_static_scheduler" OR
   NOT erased_header STREQUAL "sched-flow/ext/erased.hpp" OR
   NOT erased_caller_backed OR NOT erased_no_exceptions STREQUAL "checked_connection" OR
   NOT hosted_fixed_pool STREQUAL "fixed_thread_pool" OR
   NOT hosted_fixed_mode STREQUAL "fixed-thread-pool-owned" OR
   NOT compiler_id STREQUAL CMAKE_CXX_COMPILER_ID OR
   NOT compiler_version STREQUAL CMAKE_CXX_COMPILER_VERSION OR NOT all_configurations OR
   NOT std_expected)
  message(FATAL_ERROR "Unexpected installed package manifests")
endif()

if(expect_try_schedule)
  string(JSON try_profile GET "${features}" enabled_profiles 1)
  string(JSON try_provider GET "${features}" providers 0)
  string(JSON targets GET "${features}" targets)
  string(JSON try_header GET "${features}" public_headers 9)
  string(JSON try_token GET "${features}" partial_modules TRY-SCHEDULE stop_token)
  string(JSON try_receiver GET "${features}" partial_modules TRY-SCHEDULE receiver)
  string(JSON try_capacity GET "${features}" partial_modules TRY-SCHEDULE capacity_per_slot)
  if(NOT TARGET sched_flow::try_schedule OR NOT sched-flow_try_schedule_FOUND
     OR NOT profile_count EQUAL 2 OR NOT provider_count EQUAL 1
     OR NOT try_profile STREQUAL "TRY-SCHEDULE" OR NOT try_provider STREQUAL "linux_x86_64_signal_slot"
     OR NOT targets MATCHES "\"sched_flow::try_schedule\"" OR NOT try_header STREQUAL "sched-flow/try_schedule.hpp"
     OR NOT try_token STREQUAL "never_stop_token" OR NOT try_receiver STREQUAL "signal_schedule_receiver"
     OR NOT try_capacity EQUAL 1)
    message(FATAL_ERROR "The installed TRY-SCHEDULE capability does not match the selected provider")
  endif()
else()
  if(NOT profile_count EQUAL 1 OR provider_count OR TARGET sched_flow::try_schedule
     OR sched-flow_try_schedule_FOUND OR features MATCHES "TRY-SCHEDULE|try_schedule")
    message(FATAL_ERROR "A package without the signal provider advertises TRY-SCHEDULE")
  endif()
  foreach(header_dir IN LISTS header_dirs)
    if(EXISTS "${header_dir}/sched-flow/try_schedule.hpp")
      message(FATAL_ERROR "TRY-SCHEDULE header installed without its provider")
    endif()
  endforeach()
endif()

add_executable(consumer main.cpp)
set_target_properties(consumer PROPERTIES CXX_EXTENSIONS OFF CXX_SCAN_FOR_MODULES OFF)
target_link_libraries(consumer PRIVATE sched_flow::core)
target_compile_definitions(consumer PRIVATE "EXPECTED_VERSION=\"${sched-flow_VERSION}\"")

enable_testing()
add_test(NAME consumer.runs COMMAND consumer)
include(queue.cmake)
add_queue_tests(consumer "${CMAKE_CURRENT_SOURCE_DIR}")

if(expect_try_schedule)
  set(try_schedule_audit_script "${CMAKE_CURRENT_SOURCE_DIR}/try_schedule/audit.cmake")
  include(try_schedule/signal-test.cmake)
  add_signal_schedule_test(consumer.try-schedule)
endif()

add_executable(consumer-stop stop.cpp)
set_target_properties(consumer-stop PROPERTIES CXX_EXTENSIONS OFF CXX_SCAN_FOR_MODULES OFF)
target_link_libraries(consumer-stop PRIVATE sched_flow::core)
add_test(NAME consumer.stop COMMAND consumer-stop)

add_executable(consumer-execution execution.cpp)
set_target_properties(consumer-execution PROPERTIES CXX_EXTENSIONS OFF CXX_SCAN_FOR_MODULES OFF)
target_link_libraries(consumer-execution PRIVATE sched_flow::core)
add_test(NAME consumer.execution COMMAND consumer-execution)

add_executable(consumer-domains domains.cpp domain-query-mandates.cpp)
set_target_properties(consumer-domains PROPERTIES CXX_EXTENSIONS OFF CXX_SCAN_FOR_MODULES OFF)
target_link_libraries(consumer-domains PRIVATE sched_flow::core)
add_test(NAME consumer.domains COMMAND consumer-domains)

function(check_domain_mandate variant diagnostic)
  set(CMAKE_TRY_COMPILE_TARGET_TYPE STATIC_LIBRARY)
  try_compile(accepted
    SOURCES "${CMAKE_CURRENT_SOURCE_DIR}/domain-query-mandates.cpp"
    COMPILE_DEFINITIONS "-D${variant}"
    LINK_LIBRARIES sched_flow::core
    CXX_EXTENSIONS OFF
    NO_CACHE
    OUTPUT_VARIABLE compiler_output
  )
  if(accepted OR NOT compiler_output MATCHES "${diagnostic}")
    message(FATAL_ERROR "${variant}: expected '${diagnostic}'\n${compiler_output}")
  endif()
endfunction()

check_domain_mandate(BAD_DOMAIN "get_domain query must be nonthrowing")
check_domain_mandate(BAD_COMPLETION_SCHEDULER "get_completion_scheduler query must return a scheduler")
check_domain_mandate(THROWING_COMPLETION_SCHEDULER "get_completion_scheduler query must be nonthrowing")
check_domain_mandate(BAD_CURRENT_SCHEDULER "get_scheduler query must return a scheduler")
check_domain_mandate(BAD_SCHEDULER_CATEGORY "get_completion_scheduler query must return a scheduler")
check_domain_mandate(BAD_ALLOCATOR "get_allocator query must be nonthrowing")
check_domain_mandate(BAD_DELEGATION "get_delegation_scheduler query must be nonthrowing")
check_domain_mandate(BAD_ENV "get_env member must be nonthrowing")
check_domain_mandate(BAD_ENV_RESULT "get_env member must return a queryable environment")
check_domain_mandate(BAD_STOP "get_stop_token query must be noexcept")
check_domain_mandate(BAD_STOP_RESULT "get_stop_token query must return a stoppable_token")
check_domain_mandate(BAD_PROGRESS "get_forward_progress_guarantee query must be nonthrowing")
check_domain_mandate(BAD_PROGRESS_RESULT "get_forward_progress_guarantee query must return forward_progress_guarantee")
check_domain_mandate(BAD_FORWARDING "forwarding_query customization must be noexcept")
check_domain_mandate(BAD_FORWARDING_RESULT "forwarding_query customization must return bool")

add_executable(consumer-execution-no-exceptions execution.cpp)
set_target_properties(consumer-execution-no-exceptions PROPERTIES
  CXX_EXTENSIONS OFF CXX_SCAN_FOR_MODULES OFF)
target_link_libraries(consumer-execution-no-exceptions PRIVATE sched_flow::core)
target_compile_definitions(consumer-execution-no-exceptions PRIVATE TEST_WITHOUT_EXCEPTIONS)
target_compile_options(consumer-execution-no-exceptions PRIVATE
  "$<$<CXX_COMPILER_FRONTEND_VARIANT:GNU>:-fno-exceptions>"
  "$<$<CXX_COMPILER_FRONTEND_VARIANT:MSVC>:/EHs-;/EHc->"
)
add_test(NAME consumer.execution-no-exceptions COMMAND consumer-execution-no-exceptions)

foreach(target IN ITEMS consumer-inline-senders consumer-inline-senders-no-exceptions)
  add_executable("${target}" inline-senders.cpp)
  set_target_properties("${target}" PROPERTIES CXX_EXTENSIONS OFF CXX_SCAN_FOR_MODULES OFF)
  target_link_libraries("${target}" PRIVATE sched_flow::core)
  add_test(NAME "${target}" COMMAND "${target}")
endforeach()
target_compile_definitions(consumer-inline-senders-no-exceptions PRIVATE TEST_WITHOUT_EXCEPTIONS)
target_compile_options(consumer-inline-senders-no-exceptions PRIVATE
  "$<$<CXX_COMPILER_FRONTEND_VARIANT:GNU>:-fno-exceptions>"
  "$<$<CXX_COMPILER_FRONTEND_VARIANT:MSVC>:/EHs-;/EHc->"
)

add_executable(consumer-hosted hosted-tests.cpp)
set_target_properties(consumer-hosted PROPERTIES CXX_EXTENSIONS OFF CXX_SCAN_FOR_MODULES OFF)
target_link_libraries(consumer-hosted PRIVATE sched_flow::core)
add_test(NAME consumer.hosted COMMAND consumer-hosted)
set_tests_properties(consumer.hosted PROPERTIES TIMEOUT 10)

add_executable(consumer-hosted-no-exceptions hosted-example.cpp)
set_target_properties(consumer-hosted-no-exceptions PROPERTIES
  CXX_EXTENSIONS OFF CXX_SCAN_FOR_MODULES OFF)
target_link_libraries(consumer-hosted-no-exceptions PRIVATE sched_flow::core)
target_compile_options(consumer-hosted-no-exceptions PRIVATE
  "$<$<CXX_COMPILER_FRONTEND_VARIANT:GNU>:-fno-exceptions>"
  "$<$<CXX_COMPILER_FRONTEND_VARIANT:MSVC>:/EHs-;/EHc->"
)
add_test(NAME consumer.hosted-no-exceptions COMMAND consumer-hosted-no-exceptions)

foreach(target IN ITEMS consumer-hosted-regressions consumer-hosted-regressions-no-exceptions)
  add_executable("${target}" hosted-regressions.cpp)
  set_target_properties("${target}" PROPERTIES CXX_EXTENSIONS OFF CXX_SCAN_FOR_MODULES OFF)
  target_link_libraries("${target}" PRIVATE sched_flow::core)
  add_test(NAME "${target}.stop" COMMAND "${target}" stop)
  add_test(NAME "${target}.deadline" COMMAND "${target}" deadline)
endforeach()
target_compile_definitions(consumer-hosted-regressions-no-exceptions PRIVATE TEST_WITHOUT_EXCEPTIONS)
target_compile_options(consumer-hosted-regressions-no-exceptions PRIVATE
  "$<$<CXX_COMPILER_FRONTEND_VARIANT:GNU>:-fno-exceptions>"
  "$<$<CXX_COMPILER_FRONTEND_VARIANT:MSVC>:/EHs-;/EHc->"
)
foreach(target IN ITEMS consumer-erased consumer-erased-no-exceptions)
  add_executable("${target}" erased.cpp erased-allocation.cpp)
  set_target_properties("${target}" PROPERTIES CXX_EXTENSIONS OFF CXX_SCAN_FOR_MODULES OFF)
  target_link_libraries("${target}" PRIVATE sched_flow::core)
  add_test(NAME "${target}" COMMAND "${target}")
endforeach()
target_compile_definitions(consumer-erased-no-exceptions PRIVATE TEST_WITHOUT_EXCEPTIONS)
target_compile_options(consumer-erased-no-exceptions PRIVATE
  "$<$<CXX_COMPILER_FRONTEND_VARIANT:GNU>:-fno-exceptions>"
  "$<$<CXX_COMPILER_FRONTEND_VARIANT:MSVC>:/EHs-;/EHc->"
)

add_executable(consumer-erased-domain erased-domain.cpp erased-allocation.cpp)
set_target_properties(consumer-erased-domain PROPERTIES
  CXX_EXTENSIONS OFF CXX_SCAN_FOR_MODULES OFF)
target_link_libraries(consumer-erased-domain PRIVATE sched_flow::core)
add_test(NAME consumer.erased-domain COMMAND consumer-erased-domain)

add_executable(consumer-fixed-pool fixed-pool.cpp)
set_target_properties(consumer-fixed-pool PROPERTIES
  CXX_EXTENSIONS OFF CXX_SCAN_FOR_MODULES OFF)
target_link_libraries(consumer-fixed-pool PRIVATE sched_flow::hosted)
get_target_property(hosted_links sched_flow::hosted INTERFACE_LINK_LIBRARIES)
if(NOT hosted_links MATCHES "^sched_flow::core($|;)" OR
   hosted_links MATCHES "sched-flow-cpu-admission")
  message(FATAL_ERROR "Unexpected fixed pool link interface: ${hosted_links}")
endif()
add_test(NAME consumer.fixed-pool COMMAND consumer-fixed-pool)
set_tests_properties(consumer.fixed-pool PROPERTIES TIMEOUT 10)

add_executable(consumer-cpu cpu.cpp)
set_target_properties(consumer-cpu PROPERTIES
  CXX_EXTENSIONS OFF CXX_SCAN_FOR_MODULES OFF)
target_link_libraries(consumer-cpu PRIVATE sched_flow::cpu)
string(JSON kernel_schema GET "${features}" kernel_manifest_schema)
string(JSON vec_native GET "${features}" partial_modules VEC native_linux_x86_64)
string(JSON vec_count LENGTH "${features}" partial_modules VEC built_variants)
string(JSON vec_static GET "${features}" partial_modules VEC static_provider)
if(NOT target_names MATCHES "\"sched_flow::cpu\"" OR
   NOT public_headers MATCHES "\"sched-flow/cpu\\.hpp\"" OR NOT kernel_schema EQUAL 1 OR
   (vec_native AND NOT vec_count EQUAL 3) OR
   (NOT vec_native AND NOT vec_count EQUAL 0) OR vec_static)
  message(FATAL_ERROR "Unexpected installed vector feature manifest")
endif()
add_test(NAME consumer.cpu COMMAND consumer-cpu)
set_tests_properties(consumer.cpu PROPERTIES TIMEOUT 10)

include(sync-wait.cmake)

set(expected_child_facilities let_value let_error let_stopped starts_on continues_on schedule_from on)
foreach(expected IN LISTS expected_child_facilities)
  string(FIND "${execution_facilities}" "\"${expected}\"" facility_offset)
  string(FIND "${inline_static_forms}" "\"${expected}\"" static_offset)
  if(facility_offset EQUAL -1 OR static_offset EQUAL -1)
    message(FATAL_ERROR "Missing dependent operation or transition facility: ${expected}")
  endif()
endforeach()

foreach(target IN ITEMS consumer-child-operations consumer-child-operations-no-exceptions)
  add_executable("${target}" child-operations.cpp)
  set_target_properties("${target}" PROPERTIES CXX_EXTENSIONS OFF CXX_SCAN_FOR_MODULES OFF)
  target_link_libraries("${target}" PRIVATE sched_flow::core)
  add_test(NAME "${target}" COMMAND "${target}")
endforeach()
target_compile_definitions(consumer-child-operations-no-exceptions PRIVATE TEST_WITHOUT_EXCEPTIONS)
target_compile_options(consumer-child-operations-no-exceptions PRIVATE
  "$<$<CXX_COMPILER_FRONTEND_VARIANT:GNU>:-fno-exceptions>"
  "$<$<CXX_COMPILER_FRONTEND_VARIANT:MSVC>:/EHs-;/EHc->"
)

add_executable(consumer-static-child-operations static-child-operations.cpp erased-allocation.cpp)
set_target_properties(consumer-static-child-operations PROPERTIES
  CXX_EXTENSIONS OFF CXX_SCAN_FOR_MODULES OFF)
target_link_libraries(consumer-static-child-operations PRIVATE sched_flow::core)
target_compile_definitions(consumer-static-child-operations PRIVATE TEST_WITHOUT_EXCEPTIONS)
target_compile_options(consumer-static-child-operations PRIVATE
  "$<$<CXX_COMPILER_FRONTEND_VARIANT:GNU>:-fno-exceptions>"
  "$<$<CXX_COMPILER_FRONTEND_VARIANT:MSVC>:/EHs-;/EHc->"
)
add_test(NAME consumer-static-child-operations COMMAND consumer-static-child-operations)

foreach(target IN ITEMS consumer-cleanup consumer-cleanup-no-exceptions)
  add_executable("${target}" cleanup.cpp erased-allocation.cpp)
  set_target_properties("${target}" PROPERTIES CXX_EXTENSIONS OFF CXX_SCAN_FOR_MODULES OFF)
  target_link_libraries("${target}" PRIVATE sched_flow::extensions)
  add_test(NAME "${target}" COMMAND "${target}")
endforeach()
target_compile_definitions(consumer-cleanup-no-exceptions PRIVATE TEST_WITHOUT_EXCEPTIONS)
target_compile_options(consumer-cleanup-no-exceptions PRIVATE
  "$<$<CXX_COMPILER_FRONTEND_VARIANT:GNU>:-fno-exceptions>"
  "$<$<CXX_COMPILER_FRONTEND_VARIANT:MSVC>:/EHs-;/EHc->"
)

string(JSON split_correction GET "${features}" correction_ids 6)
if(NOT split_correction STREQUAL "ERR-C05")
  message(FATAL_ERROR "Missing installed split environment correction")
endif()
foreach(expected IN ITEMS split when_all when_all_with_variant bulk)
  string(FIND "${execution_facilities}" "\"${expected}\"" facility_offset)
  if(facility_offset EQUAL -1)
    message(FATAL_ERROR "Missing installed execution facility: ${expected}")
  endif()
endforeach()
foreach(expected IN ITEMS checked_static_split when_all when_all_with_variant bulk)
  string(FIND "${inline_static_forms}" "\"${expected}\"" static_offset)
  if(static_offset EQUAL -1)
    message(FATAL_ERROR "Missing installed STATIC form: ${expected}")
  endif()
endforeach()
foreach(target IN ITEMS consumer-fan consumer-fan-no-exceptions)
  add_executable("${target}" fan.cpp erased-allocation.cpp)
  set_target_properties("${target}" PROPERTIES
    CXX_EXTENSIONS OFF CXX_SCAN_FOR_MODULES OFF COMPILE_WARNING_AS_ERROR ON)
  target_link_libraries("${target}" PRIVATE sched_flow::core)
  target_compile_options("${target}" PRIVATE
    "$<$<CXX_COMPILER_FRONTEND_VARIANT:GNU>:-Wall;-Wextra;-Wpedantic>"
    "$<$<CXX_COMPILER_FRONTEND_VARIANT:MSVC>:/W4>"
  )
  add_test(NAME "${target}" COMMAND "${target}")
  set_tests_properties("${target}" PROPERTIES TIMEOUT 10)
endforeach()
target_compile_definitions(consumer-fan-no-exceptions PRIVATE TEST_WITHOUT_EXCEPTIONS)
target_compile_options(consumer-fan-no-exceptions PRIVATE
  "$<$<CXX_COMPILER_FRONTEND_VARIANT:GNU>:-fno-exceptions>"
  "$<$<CXX_COMPILER_FRONTEND_VARIANT:MSVC>:/EHs-;/EHc->"
)
string(JSON scope_backed GET "${features}" partial_modules SCOPE caller_backed)
string(JSON scope_static_forms GET "${features}" partial_modules SCOPE static_forms)
if(NOT scope_backed OR NOT scope_static_forms MATCHES "\"try_spawn_future\"")
  message(FATAL_ERROR "Unexpected installed scope capability or target")
endif()

foreach(target IN ITEMS consumer-scope consumer-scope-no-exceptions)
  add_executable("${target}" scope.cpp erased-allocation.cpp)
  set_target_properties("${target}" PROPERTIES CXX_EXTENSIONS OFF CXX_SCAN_FOR_MODULES OFF)
  target_link_libraries("${target}" PRIVATE sched_flow::extensions)
  add_test(NAME "${target}" COMMAND "${target}")
  set_tests_properties("${target}" PROPERTIES TIMEOUT 15)
endforeach()
target_compile_definitions(consumer-scope-no-exceptions PRIVATE TEST_WITHOUT_EXCEPTIONS)
target_compile_options(consumer-scope-no-exceptions PRIVATE
  "$<$<CXX_COMPILER_FRONTEND_VARIANT:GNU>:-fno-exceptions>"
  "$<$<CXX_COMPILER_FRONTEND_VARIANT:MSVC>:/EHs-;/EHc->"
)
string(JSON time_facilities GET "${features}" partial_modules TIME facilities)
foreach(facility IN ITEMS schedule_at schedule_after when_any timeout_after repeat_n)
  if(NOT time_facilities MATCHES "\"${facility}\"")
    message(FATAL_ERROR "Missing installed TIME facility: ${facility}")
  endif()
endforeach()
if(NOT public_headers MATCHES "\"sched-flow/ext/time\\.hpp\"")
  message(FATAL_ERROR "TIME header missing from the installed manifest")
endif()

foreach(target IN ITEMS consumer-time consumer-time-no-exceptions)
  add_executable("${target}" time.cpp erased-allocation.cpp)
  set_target_properties("${target}" PROPERTIES
    CXX_EXTENSIONS OFF CXX_SCAN_FOR_MODULES OFF COMPILE_WARNING_AS_ERROR ON)
  target_compile_options("${target}" PRIVATE
    "$<$<CXX_COMPILER_FRONTEND_VARIANT:GNU>:-Wall;-Wextra;-Wpedantic>"
    "$<$<CXX_COMPILER_FRONTEND_VARIANT:MSVC>:/W4>"
  )
  target_link_libraries("${target}" PRIVATE sched_flow::extensions)
  add_test(NAME "${target}" COMMAND "${target}")
  set_tests_properties("${target}" PROPERTIES TIMEOUT 10)
endforeach()
target_compile_definitions(consumer-time-no-exceptions PRIVATE TEST_WITHOUT_EXCEPTIONS)
target_compile_options(consumer-time-no-exceptions PRIVATE
  "$<$<CXX_COMPILER_FRONTEND_VARIANT:GNU>:-fno-exceptions>"
  "$<$<CXX_COMPILER_FRONTEND_VARIANT:MSVC>:/EHs-;/EHc->"
)

string(JSON handoff_facility GET "${features}" partial_modules HAND facilities 0)
string(JSON handoff_static_forms LENGTH "${features}" partial_modules HAND static_forms)
string(JSON handoff_exceptions GET "${features}" partial_modules HAND exceptions)
get_target_property(extension_headers sched_flow::extensions HEADER_SET)
if(NOT public_headers MATCHES "\"sched-flow/ext/handoff.hpp\"" OR
   NOT handoff_facility STREQUAL "deliver_on_preserving" OR handoff_static_forms OR
   NOT handoff_exceptions)
  message(FATAL_ERROR "Unexpected installed handoff capabilities")
endif()
foreach(header IN ITEMS queue cleanup scope time handoff)
  if(NOT extension_headers MATCHES "/sched-flow/ext/${header}\\.hpp(;|$)")
    message(FATAL_ERROR "Header missing from the installed extensions target: ${header}")
  endif()
endforeach()

add_executable(consumer-handoff handoff.cpp)
set_target_properties(consumer-handoff PROPERTIES CXX_EXTENSIONS OFF CXX_SCAN_FOR_MODULES OFF)
target_link_libraries(consumer-handoff PRIVATE sched_flow::extensions sched_flow::io)
add_test(NAME consumer.handoff COMMAND consumer-handoff)
set_tests_properties(consumer.handoff PROPERTIES TIMEOUT 15)

include(bulk.cmake)
