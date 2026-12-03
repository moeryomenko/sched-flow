cmake_minimum_required(VERSION 4.4)
project(SchedFlowStaticAcceptance LANGUAGES CXX)
enable_testing()

find_package(sched-flow CONFIG REQUIRED COMPONENTS hosted extensions memory io
  OPTIONAL_COMPONENTS runtime
  PATHS "${CMAKE_PREFIX_PATH}"
  PATH_SUFFIXES "${producer_libdir}/cmake/sched-flow"
  NO_DEFAULT_PATH
)

file(READ "${sched-flow_FEATURE_MANIFEST}" features)
string(JSON revision GET "${features}" design_revision)
string(JSON profile_revision TYPE "${features}" profile_revision)
string(JSON status GET "${features}" implementation_status)
string(JSON profiles GET "${features}" enabled_profiles)
if(NOT profiles MATCHES "\"STATIC\"")
  message(FATAL_ERROR "Installed manifest omits the STATIC profile")
endif()
if(NOT profile_revision STREQUAL "STRING")
  message(FATAL_ERROR "Installed manifest omits the profile revision")
endif()
string(JSON profile_revision GET "${features}" profile_revision)
string(JSON static_exceptions GET "${features}" partial_modules STATIC exceptions)
string(JSON amendments GET "${features}" partial_modules execution profile_amendment_ids)
string(JSON targets GET "${features}" targets)
if(NOT revision STREQUAL "1.1" OR NOT profile_revision STREQUAL revision OR
   NOT status STREQUAL "partial-implementation" OR static_exceptions OR
   NOT amendments MATCHES "\"A1\"" OR NOT amendments MATCHES "\"A2\"")
  message(FATAL_ERROR "Unexpected STATIC acceptance inventory")
endif()
if((targets MATCHES "\"sched_flow::runtime\"" AND NOT TARGET sched_flow::runtime) OR
   (TARGET sched_flow::runtime AND NOT targets MATCHES "\"sched_flow::runtime\""))
  message(FATAL_ERROR "Installed STATIC runtime availability differs from its manifest")
endif()
if(DEFINED expect_runtime AND
   ((expect_runtime AND NOT TARGET sched_flow::runtime) OR
    (NOT expect_runtime AND TARGET sched_flow::runtime)))
  message(FATAL_ERROR "Installed STATIC runtime availability differs from the producer")
endif()
if(named_uring AND NOT TARGET sched_flow::runtime)
  message(FATAL_ERROR "Named STATIC acceptance requires the installed runtime")
endif()

function(require_static_forms module field)
  string(JSON forms GET "${features}" partial_modules "${module}" "${field}")
  foreach(form IN LISTS ARGN)
    string(FIND "${forms}" "\"${form}\"" form_offset)
    if(form_offset EQUAL -1)
      message(FATAL_ERROR "Installed manifest omits STATIC ${module}.${form}")
    endif()
  endforeach()
endfunction()

require_static_forms(execution static_forms just just_error just_stopped read_env
  then upon_error upon_stopped sender_adaptor_closure let_value let_error let_stopped
  starts_on continues_on schedule_from on checked_static_connection when_all
  when_all_with_variant checked_static_split bulk)
require_static_forms(WAIT exceptions_disabled_forms nothrow_result_adaptors)
require_static_forms(HOSTED static_forms inline_scheduler manual_execution_context
  "run_loop.get_static_scheduler")
require_static_forms(SCOPE static_forms try_make_scope checked_nest
  nonthrowing_join try_spawn try_spawn_future)
require_static_forms(CLEANUP static_forms write_env unstoppable finally finally_always with_resource)
require_static_forms(TIME static_forms manual_timers nothrow_when_any
  nothrow_timeout_after nothrow_repeat_n_with_no_nested_storage)

# The acceptance audit below uses ELF interposition, glibc entry points and
# the LP64 Itanium C++ ABI. Do not silently run an unaudited variant.
include(CheckCXXSymbolExists)
check_cxx_symbol_exists(__GLIBC__ "features.h" glibc)
if(NOT CMAKE_SYSTEM_NAME STREQUAL "Linux" OR NOT glibc OR
   NOT CMAKE_SIZEOF_VOID_P EQUAL 8 OR
   NOT CMAKE_CXX_COMPILER_FRONTEND_VARIANT STREQUAL "GNU")
  message(FATAL_ERROR "STATIC acceptance audit requires Linux/glibc LP64 and a GNU-compatible driver")
endif()

function(add_static_probe target source)
  add_executable("${target}" "${source}" audit.cpp)
  set_target_properties("${target}" PROPERTIES
    CXX_EXTENSIONS OFF CXX_SCAN_FOR_MODULES OFF COMPILE_WARNING_AS_ERROR ON)
  target_compile_options("${target}" PRIVATE -Wall -Wextra -Wpedantic -fno-exceptions)
  target_link_libraries("${target}" PRIVATE ${CMAKE_DL_LIBS})
  foreach(symbol IN ITEMS malloc calloc realloc reallocarray aligned_alloc
    posix_memalign memalign valloc pvalloc strdup strndup free
    _Znwm _Znam _ZnwmRKSt9nothrow_t _ZnamRKSt9nothrow_t
    _ZnwmSt11align_val_t _ZnamSt11align_val_t
    _ZnwmSt11align_val_tRKSt9nothrow_t _ZnamSt11align_val_tRKSt9nothrow_t
    _ZdlPv _ZdaPv _ZdlPvm _ZdaPvm _ZdlPvRKSt9nothrow_t _ZdaPvRKSt9nothrow_t
    _ZdlPvSt11align_val_t _ZdaPvSt11align_val_t
    _ZdlPvmSt11align_val_t _ZdaPvmSt11align_val_t
    _ZdlPvSt11align_val_tRKSt9nothrow_t _ZdaPvSt11align_val_tRKSt9nothrow_t)
    target_link_options("${target}" PRIVATE "LINKER:--wrap=${symbol}")
  endforeach()
endfunction()

add_static_probe(static-portable portable.cpp)
target_link_libraries(static-portable PRIVATE sched_flow::extensions sched_flow::hosted sched_flow::memory)
add_test(NAME static.portable COMMAND static-portable)
set_tests_properties(static.portable PROPERTIES LABELS static TIMEOUT 20)

if(TARGET sched_flow::runtime)
  require_static_forms(RT agent_modes caller-driven runtime-owned)
  require_static_forms(RT facilities managed_flow managed_file_affine fixed_cpu_admission)
  string(JSON rt_static GET "${features}" partial_modules RT exceptions_disabled_forms)
  string(JSON rt_backing GET "${features}" partial_modules RT caller_backed)
  if(NOT rt_static OR NOT rt_backing)
    message(FATAL_ERROR "Installed runtime does not advertise caller-backed STATIC forms")
  endif()
  add_static_probe(static-runtime runtime.cpp)
  target_sources(static-runtime PRIVATE native-audit.cpp)
  target_link_libraries(static-runtime PRIVATE sched_flow::runtime)
  target_link_options(static-runtime PRIVATE
    "LINKER:--wrap=_ZN10sched_flow14runtime_detail5state9flow_turnEj")
  foreach(symbol IN ITEMS eventfd close io_uring_queue_init_params io_uring_queue_exit mmap mmap64 munmap)
    target_link_options(static-runtime PRIVATE "LINKER:--wrap=${symbol}")
  endforeach()
  if(named_uring)
    include("${named_uring_fixture}")
    string(JSON liburing GET "${features}" linux_liburing build_version_pin)
    require_named_uring("${liburing}")
  endif()
  foreach(mode IN ITEMS caller owned)
    foreach(phase IN ITEMS unwind capabilities development named fixed)
      set(test "static.runtime-${mode}-${phase}")
      if(phase STREQUAL "named" AND named_uring)
        add_test(NAME "${test}" COMMAND static-runtime "${mode}" "${phase}"
          "${uring_baseline_release}" "${uring_baseline_build}")
      else()
        add_test(NAME "${test}" COMMAND static-runtime "${mode}" "${phase}")
      endif()
      set_tests_properties("${test}" PROPERTIES LABELS static TIMEOUT 20)
      if(phase STREQUAL "named" AND NOT named_uring)
        set_tests_properties("${test}" PROPERTIES SKIP_RETURN_CODE 77)
      endif()
    endforeach()
  endforeach()
  add_test(NAME static.runtime-caller-cancel-pressure
    COMMAND static-runtime caller cancel-pressure)
  set_tests_properties(static.runtime-caller-cancel-pressure PROPERTIES
    LABELS static TIMEOUT 20)
  foreach(phase IN ITEMS fixed-cpu-first dispatch-stop-first transform-stop-first
                         transform-stop-after task-stop-cpu-first
                         task-stop-both-on-cpu task-stop-both-on-io
                         task-stop-callback-success task-stop-callback-stopped
                         task-stop-callback-failed)
    add_test(NAME "static.runtime-caller-${phase}"
      COMMAND static-runtime caller "${phase}")
    set_tests_properties("static.runtime-caller-${phase}" PROPERTIES
      LABELS static TIMEOUT 20)
  endforeach()
  foreach(phase IN ITEMS stale-managed-shutdown stale-managed-requested
                         stale-transform-shutdown stale-transform-requested)
    add_test(NAME "static.runtime-owned-${phase}" COMMAND static-runtime owned "${phase}")
    set_tests_properties("static.runtime-owned-${phase}" PROPERTIES
      LABELS static TIMEOUT 20)
  endforeach()
endif()
