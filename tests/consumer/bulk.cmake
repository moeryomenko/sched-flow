if(expect_bulk)
  string(JSON bulk_module GET "${features}" enabled_modules 3)
  string(JSON bulk_details GET "${features}" partial_modules BULK)
  string(JSON bulk_chunks GET "${bulk_details}" max_live_chunks)
  string(JSON bulk_chunk_width GET "${bulk_details}" max_chunk_elements)
  string(JSON bulk_caller_backed GET "${bulk_details}" caller_backed)
  string(JSON bulk_binding GET "${bulk_details}" static_binding)
  get_target_property(extension_links sched_flow::extensions INTERFACE_LINK_LIBRARIES)
  get_target_property(extension_headers sched_flow::extensions HEADER_DIRS)
  cmake_path(IS_PREFIX prefix "${extension_headers}" NORMALIZE relocated_extension)
  if(NOT bulk_module STREQUAL "BULK" OR NOT bulk_chunks EQUAL 1 OR
     NOT bulk_chunk_width EQUAL 256 OR NOT bulk_caller_backed OR
     NOT bulk_binding STREQUAL "checked_static_connection" OR
     NOT extension_links STREQUAL "sched_flow::core" OR NOT relocated_extension OR
     NOT features MATCHES "\"sched-flow/ext/bulk.hpp\"" OR
     NOT features MATCHES "\"sched_flow::extensions\"")
    message(FATAL_ERROR "Unexpected installed BULK capability or usage requirements")
  endif()
  foreach(facility IN ITEMS bulk bulk_chunked bulk_unchunked)
    foreach(inventory IN ITEMS facilities exceptions_disabled_forms)
      string(JSON forms GET "${bulk_details}" "${inventory}")
      if(NOT forms MATCHES "\"${facility}\"")
        message(FATAL_ERROR "BULK ${inventory} is missing ${facility}")
      endif()
    endforeach()
  endforeach()

  foreach(target IN ITEMS consumer-bulk consumer-bulk-no-exceptions)
    add_executable("${target}" bulk.cpp erased-allocation.cpp)
    set_target_properties("${target}" PROPERTIES
      CXX_EXTENSIONS OFF CXX_SCAN_FOR_MODULES OFF COMPILE_WARNING_AS_ERROR ON)
    target_link_libraries("${target}" PRIVATE sched_flow::extensions)
    target_compile_options("${target}" PRIVATE
      "$<$<CXX_COMPILER_FRONTEND_VARIANT:GNU>:-Wall;-Wextra;-Wpedantic>"
      "$<$<CXX_COMPILER_FRONTEND_VARIANT:MSVC>:/W4>"
    )
    add_test(NAME "${target}" COMMAND "${target}")
    set_tests_properties("${target}" PROPERTIES TIMEOUT 10)
  endforeach()
  target_compile_definitions(consumer-bulk-no-exceptions PRIVATE TEST_WITHOUT_EXCEPTIONS)
  target_compile_options(consumer-bulk-no-exceptions PRIVATE
    "$<$<CXX_COMPILER_FRONTEND_VARIANT:GNU>:-fno-exceptions>"
    "$<$<CXX_COMPILER_FRONTEND_VARIANT:MSVC>:/EHs-;/EHc->"
  )
elseif(sched-flow_bulk_FOUND OR features MATCHES "\"BULK\"|sched-flow/ext/bulk.hpp")
  message(FATAL_ERROR "A package with BULK disabled advertises the capability")
else()
  get_target_property(extension_headers sched_flow::extensions HEADER_DIRS)
  foreach(header_dir IN LISTS header_dirs extension_headers)
    if(EXISTS "${header_dir}/sched-flow/ext/bulk.hpp")
      message(FATAL_ERROR "BULK header installed with the extension disabled")
    endif()
  endforeach()
endif()
