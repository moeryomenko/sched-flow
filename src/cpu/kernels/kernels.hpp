#pragma once

#include "platform.hpp"

#include "fabric.hpp"

#include <cstddef>
#include <span>

namespace sched_flow::cpu::detail {

struct kernel_access {
  static auto pool(vector_scheduler scheduler) noexcept
      -> execution::fixed_thread_pool &;
  static auto domain(execution::fixed_thread_pool const &pool) noexcept
      -> kernels::capabilities;
  static auto publish(execution::fixed_thread_pool &pool,
                      workers::work const &work) noexcept
      -> workers::publication;

  static auto register_manifest(vector_scheduler scheduler,
                                kernel_manifest manifest) noexcept
      -> std::expected<kernel_handle, kernel_error>;
  static auto start(vector_scheduler scheduler, kernel_work &work) noexcept
      -> kernel_publication;
  static bool step(void *context) noexcept;
};

} // namespace sched_flow::cpu::detail

namespace sched_flow::cpu::kernels {

inline constexpr std::size_t affine_elements = 4096;
inline constexpr std::size_t line_bytes = 64;
inline constexpr std::size_t max_probe_rounds = 8;
inline constexpr auto affine_lines =
    affine_elements * sizeof(float) / line_bytes;
inline constexpr admission::traffic maximum_charge{2 * (affine_lines + 1),
                                                   affine_lines + 1, 64, 64};

using affine_kernel = void(std::span<std::byte const> input,
                           std::span<std::byte> output, dispatch_options params,
                           store_mode stores) noexcept;

void affine_avx2(std::span<std::byte const> input, std::span<std::byte> output,
                 dispatch_options params, store_mode stores) noexcept;
void affine_fma(std::span<std::byte const> input, std::span<std::byte> output,
                dispatch_options params, store_mode stores) noexcept;
void affine_avx512(std::span<std::byte const> input,
                   std::span<std::byte> output, dispatch_options params,
                   store_mode stores) noexcept;
bool probe_avx2(std::span<std::byte const> input,
                detail::kernel_work::probe_state &state, std::uint8_t rounds,
                bool prefetch) noexcept;

} // namespace sched_flow::cpu::kernels
