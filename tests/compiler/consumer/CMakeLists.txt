cmake_minimum_required(VERSION 4.4)
project(sched-flow-compiled-recipe LANGUAGES CXX)

find_package(sched-flow CONFIG REQUIRED COMPONENTS flow hosted
  PATHS "${CMAKE_PREFIX_PATH}" PATH_SUFFIXES "${libdir}/cmake/sched-flow"
  NO_DEFAULT_PATH)

set(recipe "${CMAKE_CURRENT_SOURCE_DIR}/recipe.cpp")
set(generated "${CMAKE_CURRENT_BINARY_DIR}/generated")
add_custom_command(OUTPUT "${generated}/plan.hpp" "${generated}/manifest.json"
  COMMAND "${CMAKE_COMMAND}" -E make_directory "${generated}"
  COMMAND "${recipe_tool}" generate "${recipe}" "${sched-flow_FEATURE_MANIFEST}" "${generated}"
  DEPENDS "${recipe_tool}" "${recipe}" "${sched-flow_FEATURE_MANIFEST}"
  VERBATIM)
add_custom_target(checked-recipe
  COMMAND "${recipe_tool}" check "${recipe}" "${sched-flow_FEATURE_MANIFEST}" "${generated}"
  DEPENDS "${generated}/plan.hpp" "${generated}/manifest.json"
  VERBATIM)

add_executable(compiler-recipe main.cpp)
# Isolate the recipe's code-generation flags from consumer flags.
add_library(recipe-body OBJECT recipe.cpp)
target_compile_features(recipe-body PRIVATE cxx_std_23)
target_compile_options(recipe-body PRIVATE --target=x86_64-unknown-linux-gnu
  -march=x86-64 -nostdinc -O2 -ffp-contract=off -pedantic-errors -Werror -Wdate-time)
set_target_properties(recipe-body compiler-recipe PROPERTIES
  CXX_EXTENSIONS OFF CXX_SCAN_FOR_MODULES OFF)
add_dependencies(recipe-body checked-recipe)
add_dependencies(compiler-recipe checked-recipe)
target_include_directories(compiler-recipe PRIVATE "${generated}")
target_link_libraries(compiler-recipe PRIVATE
  recipe-body sched_flow::flow sched_flow::hosted)

enable_testing()
add_test(NAME consumer.generated-flow COMMAND compiler-recipe)
