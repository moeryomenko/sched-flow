#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <vector>

namespace saturated {
class permit_controller {
public:
  using time = std::int64_t;
  static constexpr time window = 100'000'000;
  static constexpr time dwell = 500'000'000;
  static constexpr std::size_t cohort_windows = 3;
  static constexpr std::size_t max_window_samples = 8192;
  static constexpr std::size_t min_cohort_samples = 100;
  enum class reason { explore, guard_failed, phase_reset, insufficient };
  struct request {
    unsigned limit;
    reason why;
  };
  struct cohort {
    time start{};
    std::uint64_t units{};
    std::array<std::size_t, 2> samples{};
    std::array<time, 2> p99{};
  };
  struct observation {
    time start{};
    time completed_at{};
    unsigned phase{}, limit{};
    bool eligible{}, usable{}, backlog{}, overflow{}, retained{};
    std::uint64_t units{};
    std::array<std::size_t, 2> samples{};
    std::array<time, 2> p99{};
    std::optional<cohort> guard;
  };

  explicit permit_controller(unsigned ves_percent)
      : required_{ves_percent != 100, ves_percent != 0} {
    for (auto &samples : latency_)
      samples.reserve(max_window_samples);

    for (auto &slot : history_)
      for (auto &samples : slot.latency)
        samples.reserve(max_window_samples);

    scratch_.reserve(cohort_windows * max_window_samples);
  }

  void begin(time start) noexcept {
    phase_ = 0;

    clear_history();

    applied_at_ = start;
    reset_window(start);
  }

  auto record(bool vector, unsigned phase, time submitted, time retired,
              std::uint64_t units) -> std::optional<time> {
    if (phase != phase_ || submitted < applied_at_ || retired < window_start_ ||
        retired >= window_start_ + window)
      return {};

    auto &samples = latency_[vector];

    if (samples.size() == max_window_samples) {
      complete_ = false;
      return {};
    }

    samples.push_back(retired - submitted);

    units_ += units;

    return window_start_;
  }

  auto take_observation() noexcept -> std::optional<observation> {
    auto result = observed_;
    observed_.reset();

    return result;
  }

  auto observe(time now, unsigned phase, bool backlog)
      -> std::optional<request> {
    if (phase != phase_) {
      phase_ = phase;

      clear_history();

      good_ = bad_ = invalid_ = 0;
      retained_ = blocked_ = false;
      phase_reset_ = limit_ == 2;
      reset_window(std::max(now, applied_at_ + window));
    }

    if (phase_reset_) {
      if (now - applied_at_ >= dwell)
        return request{1, reason::phase_reset};

      return {};
    }

    if (now < window_start_)
      return {};

    backlog_ &= backlog;

    if (now < window_start_ + window)
      return {};

    const bool eligible = complete_ && backlog_ && units_ > 0 &&
                          now - window_start_ <= window + window / 10;

    auto &current_observation = observed_.emplace(
        observation{.start = window_start_,
                    .completed_at = now,
                    .phase = phase_,
                    .limit = limit_,
                    .eligible = eligible,
                    .backlog = backlog_,
                    .overflow = !complete_,
                    .retained = retained_,
                    .units = units_,
                    .samples = {latency_[0].size(), latency_[1].size()},
                    .guard = {}});
    for (unsigned cls = 0; cls != required_.size(); ++cls)
      if (!latency_[cls].empty())
        current_observation.p99[cls] = percentile99(latency_[cls]);

    if (eligible)
      current_observation.guard = pool();
    else
      clear_history();

    const auto &sample = current_observation.guard;
    current_observation.usable =
        sample.has_value() && enough_samples(sample->samples);
    reset_window(now);

    if (!sample || !current_observation.usable) {
      good_ = bad_ = 0;

      if (!eligible || sample)
        ++invalid_;

      if (limit_ == 2 && invalid_ >= 3 && now - applied_at_ >= dwell)
        return request{1, reason::insufficient};

      return {};
    }

    invalid_ = 0;

    if (limit_ == 1) {
      if (!blocked_ && now - applied_at_ >= dwell) {
        baseline_units_ = sample->units;
        baseline_p99_ = sample->p99;

        return request{2, reason::explore};
      }

      return {};
    }

    // Cohorts sample equal exposure (three nominal windows). Observation
    // delay is excluded. Compare integer work counts at the exact 5% boundary.
    const auto minimum_gain =
        baseline_units_ / 20 + (baseline_units_ % 20 != 0);
    bool improves = sample->units >= baseline_units_ &&
                    sample->units - baseline_units_ >= minimum_gain;

    for (unsigned cls = 0; cls != required_.size(); ++cls)
      if (required_[cls])
        improves &= static_cast<double>(sample->p99[cls]) <=
                    static_cast<double>(baseline_p99_[cls]) * 1.10;

    good_ = improves ? good_ + 1 : 0;
    bad_ = improves ? 0 : bad_ + 1;
    retained_ |= good_ >= 3;
    current_observation.retained = retained_;

    if (now - applied_at_ >= dwell && bad_ >= 3)
      return request{1, reason::guard_failed};

    return {};
  }

  void applied(time now, request decision) noexcept {
    limit_ = decision.limit;
    blocked_ = decision.why == reason::guard_failed ||
               decision.why == reason::insufficient;
    applied_at_ = now;

    clear_history();

    good_ = bad_ = invalid_ = 0;
    retained_ = phase_reset_ = false;

    reset_window(now + window);
  }

  [[nodiscard]] auto limit() const noexcept -> unsigned { return limit_; }

private:
  struct window_samples {
    time start{};
    std::uint64_t units{};
    std::array<std::vector<time>, 2> latency;
  };

  static auto percentile99(std::vector<time> &samples) -> time {
    const auto rank = (samples.size() * 99 + 99) / 100;
    auto position = samples.begin() + static_cast<std::ptrdiff_t>(rank - 1);
    std::nth_element(samples.begin(), position, samples.end());

    return *position;
  }

  auto enough_samples(const std::array<std::size_t, 2> &counts) const -> bool {
    for (unsigned cls = 0; cls != required_.size(); ++cls)
      if (required_[cls] && counts[cls] < min_cohort_samples)
        return false;

    return true;
  }

  auto pool() -> std::optional<cohort> {
    auto &slot = history_[next_];
    slot.start = window_start_;
    slot.units = units_;
    slot.latency.swap(latency_);

    next_ = (next_ + 1) % history_.size();

    filled_ = std::min(filled_ + 1, history_.size());
    if (filled_ < history_.size())
      return {};

    cohort result{.start = history_[next_].start};
    for (const auto &entry : history_)
      result.units += entry.units;

    for (unsigned cls = 0; cls != required_.size(); ++cls) {
      scratch_.clear();
      for (const auto &entry : history_)
        scratch_.insert(scratch_.end(), entry.latency[cls].begin(),
                        entry.latency[cls].end());

      result.samples[cls] = scratch_.size();
      if (!scratch_.empty())
        result.p99[cls] = percentile99(scratch_);
    }

    return result;
  }

  void clear_history() noexcept { next_ = filled_ = 0; }

  void reset_window(time now) noexcept {
    window_start_ = now;
    complete_ = backlog_ = true;
    units_ = 0;

    for (auto &samples : latency_)
      samples.clear();
  }

  std::array<bool, 2> required_;
  std::array<std::vector<time>, 2> latency_;
  time applied_at_{}, window_start_{};
  std::uint64_t units_{};
  std::array<window_samples, cohort_windows> history_;
  std::vector<time> scratch_;
  std::size_t next_{}, filled_{};
  std::uint64_t baseline_units_{};
  std::array<time, 2> baseline_p99_{};
  std::optional<observation> observed_;
  unsigned phase_{}, limit_{1}, good_{}, bad_{}, invalid_{};
  bool complete_{true}, backlog_{true}, retained_{}, phase_reset_{}, blocked_{};
};
} // namespace saturated
