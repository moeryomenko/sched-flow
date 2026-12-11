#pragma once

#include "fabric.hpp"
#include "native.hpp"

#include <sched-flow/runtime.hpp>

namespace sched_flow::runtime_detail {

using metrics_clock = std::chrono::steady_clock;
using metrics_time = metrics_clock::time_point;

struct metrics_engine {
  explicit metrics_engine(offer_observer &offers,
                          bool parallel_cpu = false) noexcept
      : offers_(offers), parallel_cpu_(parallel_cpu) {}

  enum class delay : std::uint8_t {
    acceptance,
    delivery,
    expiration,
    dependency,
    cpu_queue,
    device,
    retirement,
    downstream,
    count,
  };

  auto accept(offer_stamp, flow::flow_handle) noexcept -> metrics_time;
  void expire(offer_stamp, metrics_time) noexcept;
  auto deliver(offer_stamp, flow::flow_handle, metrics_time) noexcept
      -> metrics_time;
  void complete() noexcept;
  void record(runtime_trace_lane, runtime_trace_event) noexcept;
  void record_submission(offer_stamp, runtime_trace_event) noexcept;
  void observe(delay, metrics_clock::duration) noexcept;

  auto sample_offers() const noexcept -> runtime_offer_metrics;
  auto losses() const noexcept -> std::array<std::uint64_t, 3>;
  auto producer_losses() const noexcept -> std::uint64_t {
    return offers_.producer_losses.load(std::memory_order_relaxed);
  }
  auto drain(runtime_trace_lane, std::span<runtime_trace_event>) noexcept
      -> std::size_t;

private:
  using counter = std::atomic<std::uint64_t>;
  static_assert(counter::is_always_lock_free);
  static_assert(std::atomic<metrics_clock::rep>::is_always_lock_free);
  offer_observer &offers_;
  bool const parallel_cpu_;
  trace_buffer io_trace_;
  trace_buffer cpu_trace_;
  std::atomic_flag writing_cpu_{};
  counter cpu_writer_losses_{};
  std::array<std::array<counter, runtime_latency_histogram{}.size()>,
             static_cast<std::size_t>(delay::count)>
      latency_{};
  counter accepted_{};
  counter delivered_{};
  counter expired_{};
  counter unfinished_{};
  std::atomic<metrics_clock::rep> unfinished_since_{};
};

auto cpu_charge(cpu::admission::traffic const &) noexcept -> runtime_cpu_charge;

struct node_observation {
  struct cpu_timing {
    std::uint64_t epoch{};
    metrics_time published{};
    metrics_time started{};
    metrics_time ended{};
    std::chrono::nanoseconds service{};
    std::chrono::nanoseconds queue{};
  };

  metrics_engine *metrics{};
  runtime_trace_event identity;
  std::size_t prerequisites{};
  bool blocked{};
  metrics_time committed{};
  metrics_time retirement{};
  io::stop_reason terminal_stop{};
  std::optional<io::request_identity> terminal_request{};
  std::optional<cpu_timing> probe_timing{};

  void emit(runtime_transition) const noexcept;
  void local_start() const noexcept;
  auto cpu_observer() noexcept -> cpu::workers::work_observer;
  auto file_observer() noexcept -> io::uring::transfer_observer;
};

struct flow_observation {
  explicit flow_observation(std::span<node_observation> backing) noexcept
      : nodes(backing) {}

  void begin(metrics_engine &, offer_stamp, flow::flow_handle,
             std::span<flow::node const>, std::span<flow::edge const>) noexcept;
  void terminal(flow::node_id, flow::outcome, bool skipped = false,
                io::io_error const * = nullptr) noexcept;
  void memory_released() const noexcept;
  auto deliver() const noexcept -> metrics_time;

  metrics_engine *metrics{};
  offer_stamp offer{};
  flow::flow_handle identity;
  std::span<flow::edge const> edges;
  metrics_time accepted_at{};
  metrics_time last_terminal{};
  bool expired{};
  std::span<node_observation> nodes;
};
} // namespace sched_flow::runtime_detail
