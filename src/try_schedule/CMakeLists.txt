if(CMAKE_CROSSCOMPILING OR NOT CMAKE_SYSTEM_NAME STREQUAL "Linux"
   OR NOT CMAKE_SYSTEM_PROCESSOR STREQUAL "x86_64"
   OR NOT CMAKE_SIZEOF_VOID_P EQUAL 8 OR NOT SCHED_FLOW_STANDARD_LIBRARY STREQUAL "libstdc++"
   OR CMAKE_CONFIGURATION_TYPES OR NOT CMAKE_BUILD_TYPE STREQUAL "Release"
   OR NOT CMAKE_CXX_COMPILER_FRONTEND_VARIANT STREQUAL "GNU"
   OR NOT ((CMAKE_CXX_COMPILER_ID STREQUAL "GNU" AND CMAKE_CXX_COMPILER_VERSION VERSION_EQUAL "16.2.1")
       OR (CMAKE_CXX_COMPILER_ID STREQUAL "Clang" AND CMAKE_CXX_COMPILER_VERSION VERSION_EQUAL "23.1.5")))
  message(FATAL_ERROR "TRY-SCHEDULE requires a selected native Linux x86-64 Release toolchain. See docs/api/try_schedule.md.")
endif()

set(CMAKE_TRY_COMPILE_CONFIGURATION Release)
try_compile(try_schedule_abi
  SOURCE_FROM_CONTENT abi.cpp
    "#include \"${CMAKE_CURRENT_SOURCE_DIR}/abi.hpp\"\nint main() {}"
  CXX_STANDARD 23 CXX_STANDARD_REQUIRED ON CXX_EXTENSIONS OFF NO_CACHE
  OUTPUT_VARIABLE abi_probe
)
if(NOT try_schedule_abi)
  message(FATAL_ERROR "TRY-SCHEDULE requires the selected libc and C++ library ABI.\n${abi_probe}")
endif()

find_program(SCHED_FLOW_TRY_OBJDUMP NAMES objdump REQUIRED)
add_library(sched-flow-try-schedule-start OBJECT start.cpp)
set_target_properties(sched-flow-try-schedule-start PROPERTIES
  CXX_EXTENSIONS OFF
  CXX_SCAN_FOR_MODULES OFF
  CXX_VISIBILITY_PRESET hidden
  COMPILE_WARNING_AS_ERROR ON
  INTERPROCEDURAL_OPTIMIZATION OFF
)
target_link_libraries(sched-flow-try-schedule-start PRIVATE sched_flow::core)
target_include_directories(sched-flow-try-schedule-start PRIVATE "${PROJECT_SOURCE_DIR}/include")
target_compile_options(sched-flow-try-schedule-start PRIVATE
  -Wall -Wextra -Wpedantic -fno-exceptions
)

set(audit_script "${CMAKE_CURRENT_SOURCE_DIR}/audit.cmake")
set(audit_stamp "${CMAKE_CURRENT_BINARY_DIR}/start-audited")
add_custom_command(OUTPUT "${audit_stamp}"
  COMMAND "${CMAKE_COMMAND}"
    "-Dobjdump=${SCHED_FLOW_TRY_OBJDUMP}" "-Dartifact=$<TARGET_OBJECTS:sched-flow-try-schedule-start>"
    -P "${audit_script}"
  COMMAND "${CMAKE_COMMAND}" -E touch "${audit_stamp}"
  DEPENDS $<TARGET_OBJECTS:sched-flow-try-schedule-start> "${audit_script}"
  VERBATIM
)
add_custom_target(sched-flow-try-schedule-audit DEPENDS "${audit_stamp}")

add_library(sched-flow-try-schedule STATIC $<TARGET_OBJECTS:sched-flow-try-schedule-start>)
add_library(sched_flow::try_schedule ALIAS sched-flow-try-schedule)
add_dependencies(sched-flow-try-schedule sched-flow-try-schedule-audit)
set_target_properties(sched-flow-try-schedule PROPERTIES EXPORT_NAME try_schedule)
target_link_libraries(sched-flow-try-schedule PUBLIC sched_flow::core)
target_sources(sched-flow-try-schedule PUBLIC
  FILE_SET HEADERS
  BASE_DIRS "${PROJECT_SOURCE_DIR}/include"
  FILES "${PROJECT_SOURCE_DIR}/include/sched-flow/try_schedule.hpp"
)
install(CODE "
  execute_process(COMMAND \"${CMAKE_COMMAND}\"
    \"-Dobjdump=${SCHED_FLOW_TRY_OBJDUMP}\" \"-Dartifact=$<TARGET_OBJECTS:sched-flow-try-schedule-start>\"
    -P \"${audit_script}\" COMMAND_ERROR_IS_FATAL ANY)
  execute_process(COMMAND \"${CMAKE_COMMAND}\"
    \"-Dobjdump=${SCHED_FLOW_TRY_OBJDUMP}\" \"-Dartifact=$<TARGET_FILE:sched-flow-try-schedule>\"
    -P \"${audit_script}\" COMMAND_ERROR_IS_FATAL ANY)
")
