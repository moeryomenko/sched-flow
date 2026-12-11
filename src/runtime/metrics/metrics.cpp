#include "state.hpp"

#include <algorithm>

namespace sched_flow::runtime_detail {
namespace {
using enum runtime_transition;
constexpr auto flow_route = flow::route{flow::domain::control, 0, 0};

auto latency_bucket(metrics_clock::duration duration) noexcept -> std::size_t {
  const auto bucket =
      std::ranges::lower_bound(runtime_latency_bounds, duration);

  return static_cast<std::size_t>(bucket - runtime_latency_bounds.begin());
}

auto sample_histogram(auto const &counts) noexcept
    -> runtime_latency_histogram {
  runtime_latency_histogram result{};
  std::ranges::transform(counts, result.begin(), [](auto const &count) {
    return count.load(std::memory_order_relaxed);
  });

  return result;
}
} // namespace

auto cpu_charge(cpu::admission::traffic const &charge) noexcept
    -> runtime_cpu_charge {
  return {charge[0], charge[1], charge[2], charge[3]};
}

auto offer_observer::offer() noexcept -> offer_stamp {
  const auto now = metrics_clock::now();

  validating.fetch_add(1, std::memory_order_relaxed);
  const auto id = offered.fetch_add(1, std::memory_order_relaxed) + 1;

  static std::atomic<std::uint64_t> next_producer{1};
  thread_local const auto producer =
      next_producer.fetch_add(1, std::memory_order_relaxed);
  offer_stamp stamp{id, now, producer};

  for (auto &slot : producers_) {
    auto owner = slot.owner.load(std::memory_order_relaxed);
    if (owner == producer ||
        (!owner && slot.owner.compare_exchange_strong(
                       owner, producer, std::memory_order_relaxed))) {
      stamp.trace = &slot.trace;
      break;
    }
  }

  record(stamp, {.time = now,
                 .transition = runtime_transition::offered,
                 .route = flow_route});

  return stamp;
}

void offer_observer::reject(offer_stamp offer,
                            flow::flow_error error) noexcept {
  reject(offer, runtime_trace_event{.rejection = error});
}

void offer_observer::reject(offer_stamp offer, runtime_error error) noexcept {
  reject(offer, runtime_trace_event{.runtime_rejection = error});
}

void offer_observer::reject(offer_stamp offer,
                            runtime_trace_event event) noexcept {
  event.time = metrics_clock::now();
  event.transition = runtime_transition::rejected;
  event.route = flow_route;

  rejection_latency[latency_bucket(event.time - offer.time)].fetch_add(
      1, std::memory_order_relaxed);
  rejected.fetch_add(1, std::memory_order_relaxed);
  validating.fetch_sub(1, std::memory_order_relaxed);
  record(offer, event);
}

void offer_observer::record(offer_stamp stamp,
                            runtime_trace_event event) noexcept {
  if (!stamp.trace) {
    producer_losses.fetch_add(1, std::memory_order_relaxed);
    return;
  }

  event.owner_generation = generation;
  event.offer = stamp.id;
  event.producer = stamp.producer;
  stamp.trace->record(event);
}

auto offer_observer::drain(std::span<runtime_trace_event> output) noexcept
    -> std::size_t {
  const auto start = next_reader_.fetch_add(1, std::memory_order_relaxed);

  std::size_t total = 0;

  for (std::size_t n = 0; n != producers_.size() && !output.empty(); ++n) {
    const auto count =
        producers_[(start + n) % producers_.size()].trace.drain(output);
    total += count;
    output = output.subspan(count);
  }

  return total;
}

auto offer_observer::losses() const noexcept -> std::uint64_t {
  auto total = producer_losses.load(std::memory_order_relaxed);
  for (auto const &slot : producers_)
    total += slot.trace.losses();

  return total;
}

auto metrics_engine::accept(offer_stamp offer,
                            flow::flow_handle handle) noexcept -> metrics_time {
  const auto now = metrics_clock::now();

  unfinished_since_.store(offer.time.time_since_epoch().count());
  unfinished_.store(offer.id);
  observe(delay::acceptance, now - offer.time);
  accepted_.fetch_add(1, std::memory_order_relaxed);
  offers_.validating.fetch_sub(1, std::memory_order_relaxed);
  record_submission(offer, {.time = now,
                            .flow = handle,
                            .transition = accepted,
                            .route = flow_route});

  return now;
}

void metrics_engine::expire(offer_stamp offer, metrics_time now) noexcept {
  observe(delay::expiration, now - offer.time);
  expired_.fetch_add(1, std::memory_order_relaxed);
}

auto metrics_engine::deliver(offer_stamp offer, flow::flow_handle handle,
                             metrics_time last_terminal) noexcept
    -> metrics_time {
  const auto now = metrics_clock::now();
  observe(delay::delivery, now - offer.time);
  observe(delay::downstream, now - last_terminal);
  delivered_.fetch_add(1, std::memory_order_relaxed);
  record(runtime_trace_lane::io, {.time = now,
                                  .offer = offer.id,
                                  .flow = handle,
                                  .transition = receiver_delivered,
                                  .route = flow_route});

  return now;
}

void metrics_engine::complete() noexcept { unfinished_.store(0); }

void trace_buffer::record(runtime_trace_event const &event) noexcept {
  const auto written = written_.load(std::memory_order_relaxed);
  if (written - read_.load(std::memory_order_acquire) == records_.size()) {
    lost_.fetch_add(1, std::memory_order_relaxed);
    return;
  }

  records_[written % records_.size()] = event;
  written_.store(written + 1, std::memory_order_release);
}

auto trace_buffer::drain(std::span<runtime_trace_event> output) noexcept
    -> std::size_t {
  if (output.empty() || reading_.test_and_set(std::memory_order_acquire))
    return 0;

  const auto read = read_.load(std::memory_order_relaxed);
  const auto available = written_.load(std::memory_order_acquire) - read;

  const auto count = std::min<std::uint64_t>(available, output.size());
  for (std::size_t n = 0; n != count; ++n)
    output[n] = records_[(read + n) % records_.size()];

  read_.store(read + count, std::memory_order_release);
  reading_.clear(std::memory_order_release);

  return count;
}

auto trace_buffer::losses() const noexcept -> std::uint64_t {
  return lost_.load(std::memory_order_relaxed);
}

void metrics_engine::record(runtime_trace_lane lane,
                            runtime_trace_event event) noexcept {
  event.owner_generation = offers_.generation;

  if (lane == runtime_trace_lane::io) {
    io_trace_.record(event);
    return;
  }

  if (parallel_cpu_ && writing_cpu_.test_and_set(std::memory_order_acquire)) {
    cpu_writer_losses_.fetch_add(1, std::memory_order_relaxed);
    return;
  }

  cpu_trace_.record(event);

  if (parallel_cpu_)
    writing_cpu_.clear(std::memory_order_release);
}

void metrics_engine::record_submission(offer_stamp offer,
                                       runtime_trace_event event) noexcept {
  offers_.record(offer, event);
}

auto metrics_engine::drain(runtime_trace_lane lane,
                           std::span<runtime_trace_event> output) noexcept
    -> std::size_t {
  switch (lane) {
  case runtime_trace_lane::submission:
    return offers_.drain(output);
  case runtime_trace_lane::io:
    return io_trace_.drain(output);
  case runtime_trace_lane::cpu:
    return cpu_trace_.drain(output);
  }

  return 0;
}

void metrics_engine::observe(delay kind,
                             metrics_clock::duration duration) noexcept {
  latency_[static_cast<std::size_t>(kind)][latency_bucket(duration)].fetch_add(
      1, std::memory_order_relaxed);
}

auto metrics_engine::sample_offers() const noexcept -> runtime_offer_metrics {
  const auto histogram = [this](delay kind) {
    return sample_histogram(latency_[static_cast<std::size_t>(kind)]);
  };
  runtime_offer_metrics sample{
      .offered = offers_.offered.load(std::memory_order_relaxed),
      .accepted = accepted_.load(std::memory_order_relaxed),
      .rejected = offers_.rejected.load(std::memory_order_relaxed),
      .delivered = delivered_.load(std::memory_order_relaxed),
      .expired = expired_.load(std::memory_order_relaxed),
      .validating = offers_.validating.load(std::memory_order_relaxed),
      .acceptance_latency = histogram(delay::acceptance),
      .rejection_latency = sample_histogram(offers_.rejection_latency),
      .offered_to_delivery = histogram(delay::delivery),
      .expiration_latency = histogram(delay::expiration),
      .dependency_delay = histogram(delay::dependency),
      .cpu_queue_delay = histogram(delay::cpu_queue),
      .device_service = histogram(delay::device),
      .callback_retirement = histogram(delay::retirement),
      .downstream_delivery = histogram(delay::downstream),
  };
  // The slot has one writer at a time and each publication has a new ID.
  const auto active = unfinished_.load();

  const metrics_time since{metrics_clock::duration{unfinished_since_.load()}};

  const auto now = metrics_clock::now();
  if (active && active == unfinished_.load())
    sample.unfinished = runtime_unfinished_offer{active, now - since};

  return sample;
}

auto metrics_engine::losses() const noexcept -> std::array<std::uint64_t, 3> {
  return {offers_.losses(), io_trace_.losses(),
          cpu_trace_.losses() +
              cpu_writer_losses_.load(std::memory_order_relaxed)};
}

void node_observation::emit(runtime_transition transition) const noexcept {
  auto event = identity;

  event.time = metrics_clock::now();
  event.transition = transition;

  metrics->record(runtime_trace_lane::io, event);
}

void node_observation::local_start() const noexcept {
  emit(admission_eligible);
  emit(dispatched);
  emit(execution_started);
}

auto node_observation::cpu_observer() noexcept -> cpu::workers::work_observer {
  return {
      this, +[](void *context, cpu::workers::work_transition transition,
                cpu::admission::traffic const &charge, std::size_t depth,
                cpu::admission::tick delay) noexcept {
        auto &self = *static_cast<node_observation *>(context);

        constexpr std::array transitions{admission_eligible, dispatched,
                                         execution_started, execution_ended};

        auto event = self.identity;

        event.time = metrics_clock::now();
        event.transition = transitions[static_cast<std::size_t>(transition)];
        event.cpu_charge = cpu_charge(charge);
        event.queue_depth = depth;

        if (self.probe_timing) {
          auto &timing = *self.probe_timing;

          if (event.transition == admission_eligible)
            timing.queue =
                std::max(timing.queue, std::chrono::nanoseconds{delay});
          else if (event.transition == execution_started)
            timing.started = event.time;
          else if (event.transition == execution_ended) {
            timing.service += event.time - timing.started;
            timing.ended = event.time;
          }
        }

        if (event.transition == admission_eligible)
          self.metrics->observe(metrics_engine::delay::cpu_queue,
                                std::chrono::nanoseconds{delay});

        self.metrics->record(runtime_trace_lane::cpu, event);
      }};
}

auto node_observation::file_observer() noexcept
    -> io::uring::transfer_observer {
  return {this,
          +[](void *context, io::uring::transfer_event const &sample) noexcept {
            auto &self = *static_cast<node_observation *>(context);

            auto event = self.identity;

            event.time = metrics_clock::now();
            event.request = sample.request;
            event.bytes = sample.bytes;
            event.queue_depth = sample.active;
            event.stop = sample.stop;

            using enum io::uring::transfer_transition;

            switch (sample.transition) {
            case eligible:
              event.transition = admission_eligible;

              break;
            case committed:
              self.committed = event.time;
              event.transition = dispatched;

              self.metrics->record(runtime_trace_lane::io, event);

              event.transition = native_committed;

              break;
            case result:
              self.metrics->observe(metrics_engine::delay::device,
                                    event.time - self.committed);

              event.transition = native_result;
              event.native_result = sample.result;

              break;
            case callback_retiring:
              self.retirement = event.time;
              event.transition = callback_retirement_started;

              break;
            case retired:
              self.terminal_stop = sample.stop;

              if (sample.request.valid())
                self.terminal_request = sample.request;

              if (self.retirement == metrics_time{})
                return;

              self.metrics->observe(metrics_engine::delay::retirement,
                                    event.time - self.retirement);

              event.transition = callback_retired;

              break;
            }

            self.metrics->record(runtime_trace_lane::io, event);
          }};
}

void flow_observation::begin(
    metrics_engine &engine, offer_stamp stamp, flow::flow_handle handle,
    std::span<flow::node const> plan,
    std::span<flow::edge const> dependencies) noexcept {
  metrics = &engine;
  offer = stamp;
  identity = handle;
  edges = dependencies;
  expired = false;

  auto relevant = nodes.first(plan.size());
  for (std::size_t index = 0; index != plan.size(); ++index) {
    relevant[index] = {.metrics = metrics,
                       .identity = {.offer = offer.id,
                                    .flow = identity,
                                    .node = index,
                                    .route = plan[index].target}};
  }

  for (auto const &edge : edges)
    ++relevant[edge.successor].prerequisites;

  last_terminal = accepted_at = metrics->accept(offer, identity);

  for (auto const &node : relevant) {
    if (!node.prerequisites) {
      auto event = node.identity;

      event.time = last_terminal;
      event.transition = dependency_ready;

      metrics->observe(metrics_engine::delay::dependency, {});
      metrics->record_submission(offer, event);
    }
  }
}

void flow_observation::terminal(flow::node_id index, flow::outcome outcome,
                                bool was_skipped,
                                io::io_error const *error) noexcept {
  const auto now = metrics_clock::now();

  auto event = nodes[index].identity;

  event.time = now;
  event.transition = was_skipped ? skipped : node_terminal;
  event.outcome = outcome;
  event.stop = nodes[index].terminal_stop;
  event.request = nodes[index].terminal_request;

  if (error) {
    event.stop = error->stop;

    event.file_error = error->code;
    if (error->identity.valid())
      event.request = error->identity;
  }

  metrics->record(runtime_trace_lane::io, event);

  if (!expired && event.stop == io::stop_reason::deadline &&
      outcome != flow::outcome::success) {
    expired = true;

    metrics->expire(offer, now);
  }

  for (auto const &edge : edges) {
    if (edge.predecessor != index)
      continue;

    auto &next = nodes[edge.successor];
    next.blocked |= edge.policy == flow::dependency::require_success &&
                    outcome != flow::outcome::success;

    if (!--next.prerequisites && !next.blocked) {
      auto ready = next.identity;

      ready.time = now;
      ready.transition = dependency_ready;

      metrics->observe(metrics_engine::delay::dependency, now - accepted_at);
      metrics->record(runtime_trace_lane::io, ready);
    }
  }

  last_terminal = now;
}

void flow_observation::memory_released() const noexcept {
  metrics->record(runtime_trace_lane::io,
                  {.time = metrics_clock::now(),
                   .offer = offer.id,
                   .flow = identity,
                   .transition = runtime_transition::memory_released,
                   .route = flow_route});
}

auto flow_observation::deliver() const noexcept -> metrics_time {
  return metrics->deliver(offer, identity, last_terminal);
}
} // namespace sched_flow::runtime_detail

namespace sched_flow {
auto runtime::metrics() const noexcept -> runtime_metrics {
  auto &owner = *ref_.control_->state_;

  const auto device = owner.device_account.usage();
  runtime_metrics sample{
      .owner_generation = owner.generation,
      .active_flows = owner.active_flows(),
      .managed_slot_occupied =
          owner.managed_occupied.load(std::memory_order_acquire),
      .device = {device.operations, device.bytes},
      .offers = owner.observation.sample_offers(),
      .hardware = owner.config.hardware_sampler
                      ? owner.config.hardware_sampler->latest()
                      : runtime_hardware_metrics{},
      .trace_losses = owner.observation.losses(),
      .submission_producer_losses = owner.observation.producer_losses(),
  };

  if (const auto retention = owner.config.storage.account->try_usage())
    sample.retention = *retention;

  if (const auto cpu = owner.fabric.try_usage()) {
    const auto &ledger = cpu->permits_and_tokens;
    sample.cpu = runtime_cpu_usage{cpu->occupied, cpu->delivering,
                                   ledger.active, ledger.root_balance,
                                   runtime_detail::cpu_charge(ledger.observed)};
  }

  if (owner.prefetch)
    sample.prefetch = owner.prefetch->snapshot();

  return sample;
}

auto runtime::drain_trace(runtime_trace_lane lane,
                          std::span<runtime_trace_event> output) noexcept
    -> std::size_t {
  return ref_.control_->state_->observation.drain(lane, output);
}
} // namespace sched_flow
