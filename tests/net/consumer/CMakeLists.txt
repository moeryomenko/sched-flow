cmake_minimum_required(VERSION 4.4)
project(SchedFlowNetConsumer LANGUAGES CXX)

if(producer_libdir)
  # The relocation test supplies the moved prefix and the producer's libdir.
  find_package(sched-flow CONFIG REQUIRED COMPONENTS linux_uring
    PATHS "${CMAKE_PREFIX_PATH}"
    PATH_SUFFIXES "${producer_libdir}/cmake/sched-flow"
    NO_DEFAULT_PATH
  )
else()
  find_package(sched-flow CONFIG REQUIRED COMPONENTS linux_uring)
endif()
add_executable(net-consumer main.cpp)
target_link_libraries(net-consumer PRIVATE sched_flow::linux_uring)
set_target_properties(net-consumer PROPERTIES CXX_EXTENSIONS OFF)
enable_testing()
add_test(NAME consumer.net COMMAND net-consumer)
set_tests_properties(consumer.net PROPERTIES TIMEOUT 20)
