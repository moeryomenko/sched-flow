#include <sched-flow/linux_uring.hpp>

#include <limits>

namespace sched_flow::io::linux_uring {

auto hardware_receive_support(hardware_receive_config const &config) noexcept
    -> hardware_receive_status {
  if (!config.enable)
    return hardware_receive_status::disabled;
  if (!config.interface_index || !config.receive_queue ||
      *config.receive_queue == std::numeric_limits<std::uint32_t>::max() ||
      config.interface_name.empty() || config.nic.empty() ||
      config.driver.empty() || config.firmware.empty() ||
      config.kernel_release.empty() != config.kernel_build.empty())
    return hardware_receive_status::invalid_configuration;

  // The installed NET context has no hardware receive service. A build check
  // says nothing about the live queue, DMA or the backing-area release.
#if SCHED_FLOW_URING_HAS_ZCRX
  return hardware_receive_status::unqualified;
#else
  return hardware_receive_status::interface_unavailable;
#endif
}

} // namespace sched_flow::io::linux_uring
