include(CheckCXXSourceCompiles)
include(CMakePushCheckState)

cmake_push_check_state(RESET)
set(CMAKE_REQUIRED_LIBRARIES PkgConfig::SchedFlowLiburing)
set(zcrx_interface_check "SCHED_FLOW_URING_HAS_ZCRX_${uring_major}_${uring_minor}")
check_cxx_source_compiles([=[
  #include <liburing.h>
  int main() {
    io_uring_sqe sqe{};
    sqe.zcrx_ifq_idx = 0;
    io_uring_prep_rw(IORING_OP_RECV_ZC, &sqe, -1, nullptr, 0, 0);
    io_uring_zcrx_ifq_reg registration{};
    io_uring_region_desc region{};
    io_uring_zcrx_rqe refill{};
    io_uring_zcrx_cqe completion{};
    io_uring ring{};
    return io_uring_register_ifq(&ring, &registration) +
           sizeof(registration.offsets) + sizeof(registration.rx_buf_len) +
           sizeof(region.user_addr) + IORING_MEM_REGION_TYPE_USER + sizeof(refill.off) +
           sizeof(completion.off) +
           IORING_SETUP_CQE32 + (IORING_ZCRX_AREA_MASK >> IORING_ZCRX_AREA_SHIFT);
  }
]=] "${zcrx_interface_check}")
cmake_pop_check_state()

set(SCHED_FLOW_URING_HAS_ZCRX "${${zcrx_interface_check}}")
set_property(TARGET sched-flow-linux-uring PROPERTY
  SCHED_FLOW_URING_HAS_ZCRX "${SCHED_FLOW_URING_HAS_ZCRX}")
target_compile_definitions(sched-flow-linux-uring PRIVATE
  "SCHED_FLOW_URING_HAS_ZCRX=$<BOOL:${SCHED_FLOW_URING_HAS_ZCRX}>")
target_sources(sched-flow-linux-uring PRIVATE profile.cpp)
if(SCHED_FLOW_URING_HAS_ZCRX)
  target_sources(sched-flow-linux-uring PRIVATE receive.cpp registration.cpp)
endif()
