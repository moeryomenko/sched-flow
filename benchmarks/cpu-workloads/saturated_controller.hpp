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
  enum class reason { explore, guard_failed, phase_reset, insufficient };
  struct request {
    unsigned limit;
    reason why;
  };
  struct observation {
    time start{};
    time completed_at{};
    unsigned phase{}, limit{};
    bool usable{}, backlog{}, retained{};
    std::uint64_t units{};
    std::array<std::size_t, 2> samples{};
    std::array<time, 2> p99{};
  };

  explicit permit_controller(unsigned ves_percent)
      : required_{ves_percent != 100, ves_percent != 0} {
    for (auto &samples : latency_)
      samples.reserve(8192);
  }

  void begin(time start) noexcept {
    phase_ = 0;
    applied_at_ = start;
    reset_window(start);
  }

  void record(bool vector, unsigned phase, time submitted, time retired,
              std::uint64_t units) {
    if (phase != phase_ || submitted < applied_at_ || retired < window_start_ ||
        retired >= window_start_ + window)
      return;

    auto &samples = latency_[vector];

    if (samples.size() == samples.capacity()) {
      complete_ = false;
      return;
    }

    samples.push_back(retired - submitted);

    units_ += units;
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
      baseline_ = {};
      collected_ = good_ = bad_ = invalid_ = 0;
      retained_ = blocked_ = false;
      phase_reset_ = limit_ == 2;
      reset_window(now);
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

    const auto sample = summarize(now);

    observed_ =
        observation{.start = window_start_,
                    .completed_at = now,
                    .phase = phase_,
                    .limit = limit_,
                    .usable = sample.has_value(),
                    .backlog = backlog_,
                    .retained = retained_,
                    .units = units_,
                    .samples = {latency_[0].size(), latency_[1].size()}};
    if (sample)
      for (unsigned cls = 0; cls != required_.size(); ++cls)
        observed_->p99[cls] = static_cast<time>(sample->p99[cls]);

    reset_window(now);

    if (!sample) {
      good_ = bad_ = 0;

      if (limit_ == 1) {
        collected_ = 0;
        baseline_ = {};
      } else if (++invalid_ >= 3 && now - applied_at_ >= dwell) {
        return request{1, reason::insufficient};
      }

      return {};
    }

    invalid_ = 0;

    if (limit_ == 1) {
      if (blocked_)
        return {};

      if (collected_ == 0)
        baseline_ = {};

      baseline_.rate += sample->rate;
      for (unsigned cls = 0; cls != required_.size(); ++cls)
        baseline_.p99[cls] += sample->p99[cls];

      ++collected_;
      if (collected_ >= 3 && now - applied_at_ >= dwell) {
        baseline_.rate /= collected_;
        for (auto &p99 : baseline_.p99)
          p99 /= collected_;

        return request{2, reason::explore};
      }

      return {};
    }

    bool improves = sample->rate >= baseline_.rate * 1.05;

    for (unsigned cls = 0; cls != required_.size(); ++cls)
      if (required_[cls])
        improves &= sample->p99[cls] <= baseline_.p99[cls] * 1.10;

    good_ = improves ? good_ + 1 : 0;
    bad_ = improves ? 0 : bad_ + 1;
    retained_ |= good_ >= 3;
    observed_->retained = retained_;

    if (now - applied_at_ >= dwell && bad_ >= 3)
      return request{1, reason::guard_failed};

    return {};
  }

  void applied(time now, request decision) noexcept {
    limit_ = decision.limit;
    blocked_ = decision.why == reason::guard_failed ||
               decision.why == reason::insufficient;
    applied_at_ = now;
    collected_ = good_ = bad_ = invalid_ = 0;
    retained_ = phase_reset_ = false;

    reset_window(now + window);
  }

  [[nodiscard]] auto limit() const noexcept -> unsigned { return limit_; }

private:
  struct summary {
    double rate{};
    std::array<double, 2> p99{};
  };

  auto summarize(time now) -> std::optional<summary> {
    if (!complete_ || !backlog_ || now - window_start_ > window + window / 10 ||
        units_ == 0)
      return {};

    summary result{static_cast<double>(units_) * 1e9 / window};

    for (unsigned cls = 0; cls != required_.size(); ++cls) {
      if (!required_[cls])
        continue;

      auto &samples = latency_[cls];

      if (samples.size() < 100)
        return {};

      auto position = samples.begin() + (samples.size() * 99 + 99) / 100 - 1;
      std::nth_element(samples.begin(), position, samples.end());
      result.p99[cls] = static_cast<double>(*position);
    }

    return result;
  }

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
  summary baseline_;
  std::optional<observation> observed_;
  unsigned phase_{}, limit_{1}, collected_{}, good_{}, bad_{}, invalid_{};
  bool complete_{true}, backlog_{true}, retained_{}, phase_reset_{}, blocked_{};
};
} // namespace saturated
