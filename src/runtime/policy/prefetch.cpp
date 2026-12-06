#include "prefetch.hpp"

#include <algorithm>

namespace sched_flow::runtime_detail {
namespace {
bool grew_by(std::chrono::nanoseconds current,
             std::chrono::nanoseconds previous,
             std::chrono::nanoseconds limit) noexcept {
  return current > previous && current - previous >= limit;
}
} // namespace

bool prefetch_controller::valid(runtime_prefetch_config const &c) noexcept {
  return c.window > duration::zero() && c.dwell >= c.window &&
         c.trial_limit >= c.dwell && c.trial_limit - c.dwell >= c.window &&
         c.service_regression > duration::zero() &&
         c.service_improvement > duration::zero() &&
         c.queue_growth > duration::zero() && c.minimum_samples >= 3 &&
         c.minimum_samples <= capacity;
}

prefetch_controller::prefetch_controller(runtime_prefetch_config config,
                                         time now) noexcept
    : config_(config), window_start_(now), last_change_at_(now) {
  publish();
}

bool prefetch_controller::due(time now) const noexcept {
  return now - window_start_ >= config_.window;
}

bool prefetch_controller::contains(time sample) const noexcept {
  return sample >= window_start_ && sample - window_start_ < config_.window;
}

void prefetch_controller::record(probe_sample const &sample) noexcept {
  if (sample.epoch != status_.changes || size_ == capacity ||
      !contains(sample.published) || !contains(sample.ended) ||
      !contains(sample.consumed))
    return;

  services_[size_] = sample.service;
  queues_[size_] = sample.queue;
  ++size_;
}

void prefetch_controller::record_deadline(time delivered,
                                          bool missed) noexcept {
  if (contains(delivered)) {
    ++deadline_outcomes_.eligible;
    deadline_outcomes_.missed += missed;
  }
}

void prefetch_controller::advance(
    time now, runtime_offer_metrics const &offers) noexcept {
  if (!due(now))
    return;

  const auto elapsed = (now - window_start_) / config_.window;
  if (elapsed > 1) {
    // The latest closed window had no observations; do not replay old
    // evidence or let it bridge the gap.
    size_ = 0;
    deadline_outcomes_ = {};
  }

  std::optional<timings> window;

  if (size_ >= config_.minimum_samples) {
    const auto middle = size_ / 2;
    std::nth_element(services_.begin(), services_.begin() + middle,
                     services_.begin() + size_);
    std::nth_element(queues_.begin(), queues_.begin() + middle,
                     queues_.begin() + size_);
    window = {services_[middle], queues_[middle]};
  }

  status_.samples = size_;
  status_.service_median =
      window ? std::optional{window->service} : std::nullopt;
  status_.queue_median = window ? std::optional{window->queue} : std::nullopt;
  status_.deadline_misses = deadline_outcomes_.missed;
  status_.deadline_eligible = deadline_outcomes_.eligible;
  status_.last_decision = decide(now, offers, window);
  status_.windows += static_cast<std::uint64_t>(elapsed);
  size_ = 0;
  deadline_outcomes_ = {};
  window_start_ += config_.window * elapsed;

  publish();
}

auto prefetch_controller::decide(time now, runtime_offer_metrics const &offers,
                                 std::optional<timings> window) noexcept
    -> reason {
  using enum runtime_prefetch_reason;

  const bool dwelled = now - last_change_at_ >= config_.dwell;
  if (status_.demand_only) {
    if (!dwelled)
      return dwell;

    if (offers.rejected != rejected_)
      return change(now, false, rejections_increased);

    if (deadline_outcomes_.missed) {
      if (!before_deadlines_.eligible)
        return change(now, false, deadline_miss_without_reference);
      if (static_cast<long double>(deadline_outcomes_.missed) /
              deadline_outcomes_.eligible >
          static_cast<long double>(before_deadlines_.missed) /
              before_deadlines_.eligible)
        return change(now, false, deadline_rate_increased);
    }

    if (offers.expired != expired_)
      return change(now, false, expirations_increased);

    if (offers.unfinished && grew_by(offers.unfinished->age, before_unfinished_,
                                     config_.queue_growth))
      return change(now, false, unfinished_age_regressed);
    if (window &&
        grew_by(window->queue, before_trial_.queue, config_.queue_growth))
      return change(now, false, queue_regressed);
    if (!window) {
      if (status_.trial && now - last_change_at_ >= config_.trial_limit)
        return change(now, false, insufficient_samples);

      return insufficient_samples;
    }
    if (!grew_by(before_trial_.service, window->service,
                 config_.service_improvement))
      return change(now, false, insufficient_improvement);

    status_.trial = false;

    return service_improved;
  }

  if (!window) {
    high_windows_ = 0;
    return insufficient_samples;
  }
  if (!reference_) {
    reference_ = window->service;
    return reference_recorded;
  }

  const auto increase = window->service - *reference_;
  if (increase < config_.service_regression) {
    high_windows_ = 0;

    if (increase <= config_.service_regression / 2)
      awaiting_recovery_ = false;

    return awaiting_recovery_ ? awaiting_recovery : service_stable;
  }

  if (awaiting_recovery_)
    return awaiting_recovery;

  if (high_windows_ < 2)
    ++high_windows_;
  if (high_windows_ < 2)
    return awaiting_confirmation;

  if (!dwelled)
    return dwell;

  before_trial_ = *window;
  before_unfinished_ = offers.unfinished ? offers.unfinished->age : duration{};
  rejected_ = offers.rejected;
  expired_ = offers.expired;
  before_deadlines_ = deadline_outcomes_;

  return change(now, true, service_regressed);
}

auto prefetch_controller::change(time now, bool demand_only,
                                 reason why) noexcept -> reason {
  last_change_at_ = now;
  high_windows_ = 0;
  awaiting_recovery_ = !demand_only;
  status_.demand_only = demand_only;
  status_.trial = demand_only;
  status_.last_change = why;
  ++status_.changes;

  return why;
}

void prefetch_controller::publish() noexcept {
  published_.publish({
      status_.demand_only,
      status_.trial,
      status_.changes,
      static_cast<std::uint64_t>(status_.last_change),
      static_cast<std::uint64_t>(status_.last_decision),
      status_.samples,
      static_cast<std::uint64_t>(
          status_.service_median.value_or(duration{}).count()),
      static_cast<std::uint64_t>(
          status_.queue_median.value_or(duration{}).count()),
      status_.windows,
      status_.deadline_misses,
      status_.deadline_eligible,
  });
}

auto prefetch_controller::snapshot() const noexcept
    -> std::optional<runtime_prefetch_status> {
  const auto sample = published_.read();
  if (!sample)
    return {};

  const auto &[demand, trial, changes, change_reason, decision, n, service,
               queue, windows, misses, eligible] = *sample;

  return runtime_prefetch_status{
      .demand_only = demand != 0,
      .trial = trial != 0,
      .changes = changes,
      .last_change = static_cast<reason>(change_reason),
      .last_decision = static_cast<reason>(decision),
      .samples = n,
      .service_median = n >= config_.minimum_samples
                            ? std::optional{duration{service}}
                            : std::nullopt,
      .queue_median = n >= config_.minimum_samples
                          ? std::optional{duration{queue}}
                          : std::nullopt,
      .windows = windows,
      .deadline_misses = misses,
      .deadline_eligible = eligible};
}

} // namespace sched_flow::runtime_detail
