#include "kernels.hpp"

#if defined(SCHED_FLOW_PERF_OBS_02)
#include "../../memory/diagnostic/perf.hpp"
#endif

#include <algorithm>
#include <cstring>
#include <limits>

namespace sched_flow::cpu {
namespace {

bool aligned(std::span<std::byte const> bytes, std::size_t unit) noexcept {
  return !bytes.empty() && bytes.size() % unit == 0 &&
         reinterpret_cast<std::uintptr_t>(bytes.data()) % unit == 0;
}

bool overlaps(std::span<std::byte const> left,
              std::span<std::byte const> right) noexcept {
  if (left.empty() || right.empty())
    return false;

  auto const a = reinterpret_cast<std::uintptr_t>(left.data());

  auto const b = reinterpret_cast<std::uintptr_t>(right.data());

  return a <= b ? b - a < left.size() : a - b < right.size();
}

} // namespace

auto detail::kernel_access::register_manifest(vector_scheduler scheduler,
                                              kernel_manifest manifest) noexcept
    -> std::expected<kernel_handle, kernel_error> {
  if (!kernels::valid_manifest(manifest))
    return std::unexpected(kernel_error::invalid_manifest);

  const auto &binding = scheduler.pool_;

  kernels::capabilities domain{};
  if (binding.pool)
    domain = hosted_domain(*binding.pool);
  else if (binding.backend)
    domain = binding.backend->domain(binding.backend->context);

  if (!kernels::supported(domain, manifest.isa))
    return std::unexpected(kernel_error::unsupported);

  return kernel_handle(std::move(scheduler), manifest);
}

auto register_kernel(vector_scheduler scheduler,
                     kernel_manifest manifest) noexcept
    -> std::expected<kernel_handle, kernel_error> {
  return detail::kernel_access::register_manifest(std::move(scheduler),
                                                  manifest);
}

auto detail::kernel_access::start(vector_scheduler const &scheduler,
                                  kernel_work &work,
                                  workers::fabric *reserved_fabric,
                                  workers::work_observer observer,
                                  bool demand_only, bool inplace_stop) noexcept
    -> kernel_publication {
  if (work.handle.scheduler_ != scheduler)
    return kernel_publication::wrong_pool;
  // Both probe variants have the same capabilities and binding requirements.
  // Set the operation-local certificate before declaring or spending traffic.
  if (demand_only)
    work.handle.manifest_.prefetch_next = false;

  auto const manifest = work.handle.manifest_;
  auto const input = work.bindings.input.bytes();
  auto const starts = work.bindings.starts.bytes();
  auto const output = work.bindings.output.writable_bytes();

  constexpr auto word = sizeof(std::uint32_t);
  if (!output || !aligned(input, word) || !aligned(*output, word) ||
      overlaps(input, *output))
    return kernel_publication::invalid_bindings;

  admission::traffic charge{2 * (kernels::affine_lines + 1),
                            kernels::affine_lines + 1, 0, 0};

  if (manifest.kind == kernel_kind::probe_u32) {
    if (!aligned(starts, word) || starts.size() != output->size() ||
        overlaps(starts, *output) ||
        input.size() / word > std::numeric_limits<std::int32_t>::max())
      return kernel_publication::invalid_bindings;

    auto const probes = admission::quantity{manifest.probe_rounds_per_segment} *
                        work.probe.next.size();
    charge = {probes + 8, 2, probes, manifest.prefetch_next ? probes : 0};
  } else if (work.bindings.starts || input.size() != output->size() ||
             (manifest.stores == store_mode::streaming &&
              !aligned(*output, kernels::line_bytes))) {
    return kernel_publication::invalid_bindings;
  }

  work.output = *output;

  admission::stop_check stop;
  if (work.stop_requested)
    stop = {&work, +[](void const *context) noexcept {
              auto const &item = *static_cast<kernel_work const *>(context);
              return item.stop_requested(item);
            }};

  workers::work const descriptor{
      .plan = {admission::service_class::normal, charge, {}},
      .view = workers::placement::vector,
      .context = &work,
      .execute = nullptr,
      .complete =
          +[](void *context, workers::outcome outcome) noexcept {
            auto &item = *static_cast<kernel_work *>(context);

            if (outcome != workers::outcome::value &&
                outcome != workers::outcome::stopped)
              std::terminate(); // The setup-fixed plan has no deferred error.
            item.complete(item, outcome == workers::outcome::stopped);
          },
      .step = &step,
      .reserved = reserved_fabric != nullptr,
      .observer = observer,
      .stop = stop,
      .bounded_stop = reserved_fabric != nullptr || inplace_stop};

  auto const &binding = scheduler.pool_;

  auto result = workers::publication::closed;
  if (reserved_fabric)
    result = reserved_fabric->publish(descriptor, true);
  else if (binding.pool)
    result = hosted_publish(*binding.pool, descriptor);
  else if (binding.backend)
    result = binding.backend->publish(binding.backend->context, descriptor);

  switch (result) {
  case workers::publication::accepted:
    return kernel_publication::accepted;
  case workers::publication::closed:
    return kernel_publication::closed;
  case workers::publication::full:
    return kernel_publication::queue_full;
  case workers::publication::busy:
    return kernel_publication::busy;
  case workers::publication::invalid:
    std::terminate();
  }

  std::terminate();
}

auto detail::publish_kernel(vector_scheduler const &scheduler,
                            kernel_work &work) noexcept -> kernel_publication {
  return kernel_access::start(scheduler, work);
}

auto detail::publish_kernel_with_inplace_stop(vector_scheduler const &scheduler,
                                              kernel_work &work) noexcept
    -> kernel_publication {
  return kernel_access::start(scheduler, work, nullptr, {}, false, true);
}

bool detail::kernel_access::step(void *context) noexcept {
#if SCHED_FLOW_NATIVE_VECTOR
  auto &work = *static_cast<kernel_work *>(context);

  auto const manifest = work.handle.manifest_;
  auto const input = work.bindings.input.bytes();

  if (manifest.kind == kernel_kind::affine_f32) {
    auto segment_elements = kernels::affine_elements;
#if defined(SCHED_FLOW_PERF_OBS_02)
    static_assert(kernels::affine_elements ==
                  perf_obs02::max_affine_segment_elements);
    // Streaming stores require every segment to retain cache-line alignment.
    if (manifest.stores == store_mode::temporal)
      segment_elements = perf_obs02::affine_segment_elements();
#endif
    auto const size = std::min(work.output.size() - work.cursor,
                               segment_elements * sizeof(float));
    auto src = input.subspan(work.cursor, size);
    auto dst = work.output.subspan(work.cursor, size);

    kernels::affine_kernel *code{};
    switch (manifest.isa) {
    case vector_isa::avx2:
      code = &kernels::affine_avx2;

      break;
    case vector_isa::avx2_fma:
      code = &kernels::affine_fma;

      break;
    case vector_isa::avx512f:
      code = &kernels::affine_avx512;

      break;
    }

    if (code == nullptr)
      std::terminate();

#if defined(SCHED_FLOW_PERF_OBS_02)
    const bool first_kernel_sample = perf_obs02::kernel_begin();
#endif
    code(src, dst, work.options, manifest.stores);
#if defined(SCHED_FLOW_PERF_OBS_02)
    perf_obs02::kernel_end(first_kernel_sample);
#endif
    work.cursor += size;
  } else {
    auto &state = work.probe;

    if (state.remaining == 0) {
      state.chains =
          std::min((work.output.size() - work.cursor) / sizeof(std::uint32_t),
                   state.next.size());
      std::memcpy(state.next.data(),
                  work.bindings.starts.bytes().data() + work.cursor,
                  state.chains * sizeof(std::uint32_t));
      state.remaining = manifest.probe_hops;
    }

    if (kernels::probe_avx2(input, state, manifest.probe_rounds_per_segment,
                            manifest.prefetch_next))
      return true;

    auto const size = state.chains * sizeof(std::uint32_t);
    std::memcpy(work.output.data() + work.cursor, state.next.data(), size);
    work.cursor += size;
  }

  return work.cursor != work.output.size();
#else
  static_cast<void>(context);
  std::terminate(); // No vector handle can be issued on this build.
#endif
}

} // namespace sched_flow::cpu
