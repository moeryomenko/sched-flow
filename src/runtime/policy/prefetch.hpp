#pragma once

#include <sched-flow/runtime.hpp>

namespace sched_flow::runtime_detail {

// Sole writer: I/O owner. Readers copy the published status without locking.
class prefetch_controller {
public:
  using duration = std::chrono::nanoseconds;
  using time = std::chrono::steady_clock::time_point;

  struct probe_shape {
    std::size_t input_bytes;
    std::size_t output_bytes;
    unsigned hops;
    unsigned rounds;
    bool operator==(probe_shape const &) const noexcept = default;
  };

  static bool valid(runtime_prefetch_config const &) noexcept;
  explicit prefetch_controller(runtime_prefetch_config config,
                               time now) noexcept;
  [[nodiscard]] bool match(probe_shape shape) const noexcept {
    return !shape_ || *shape_ == shape;
  }
  void bind(probe_shape shape) noexcept { shape_ = shape; }
  [[nodiscard]] bool due(time now) const noexcept;
  void advance(time now, runtime_offer_metrics const &) noexcept;
  struct probe_sample {
    std::uint64_t epoch;
    time published;
    time ended;
    time consumed;
    duration service;
    duration queue;
  };
  void record(probe_sample const &) noexcept;
  void record_deadline(time delivered, bool missed) noexcept;
  [[nodiscard]] auto snapshot() const noexcept
      -> std::optional<runtime_prefetch_status>;
  [[nodiscard]] auto status() const noexcept -> runtime_prefetch_status {
    return status_;
  }
  [[nodiscard]] bool demand_only() const noexcept {
    return status_.demand_only;
  }
  [[nodiscard]] std::uint64_t epoch() const noexcept { return status_.changes; }

private:
  static constexpr std::size_t capacity = 32;
  using reason = runtime_prefetch_reason;
  struct timings {
    duration service;
    duration queue;
  };
  struct deadlines {
    std::uint64_t missed{};
    std::uint64_t eligible{};
  };

  [[nodiscard]] bool contains(time sample) const noexcept;
  auto decide(time now, runtime_offer_metrics const &offers,
              std::optional<timings> window) noexcept -> reason;
  auto change(time now, bool demand_only, reason why) noexcept -> reason;
  void publish() noexcept;

  runtime_prefetch_config config_;
  time window_start_;
  time last_change_at_;
  std::optional<probe_shape> shape_;
  std::optional<duration> reference_;
  timings before_trial_{};
  duration before_unfinished_{};
  std::uint64_t rejected_{};
  std::uint64_t expired_{};
  deadlines deadline_outcomes_;
  deadlines before_deadlines_;
  std::array<duration, capacity> services_{};
  std::array<duration, capacity> queues_{};
  std::size_t size_{};
  unsigned high_windows_{};
  bool awaiting_recovery_{};
  runtime_prefetch_status status_{};
  detail::observation<11> published_;
};

} // namespace sched_flow::runtime_detail
