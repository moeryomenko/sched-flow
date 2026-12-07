#pragma once

#include "adaptive_counters.hpp"
#include "adaptive_credit.hpp"
#include "capacity_controller.hpp"

#include <mutex>
#include <vector>

namespace sched_flow::memory::detail {

struct adaptive_epoch_owner {
  credit_owner_id credit;
  std::size_t minimum;
  std::size_t maximum;
  std::size_t weight = 1;
};

struct adaptive_epoch_sample {
  std::optional<capacity_id> core;
  std::optional<adaptive_counters> counters;
};

enum class adaptive_pressure { normal, pressure, recovery };

// Single control-plane writer, with storage allocated at construction.
// One observation per registered owner; topology is frozen for each epoch.
class adaptive_epoch_controller {
public:
  adaptive_epoch_controller(std::shared_ptr<adaptive_credit_domain>,
                            std::span<const adaptive_epoch_owner>,
                            capacity_policy, unsigned recovery_epochs);

  bool run(std::span<const adaptive_epoch_sample>, std::uint64_t topology,
           std::size_t budget, bool pressure) noexcept;
  adaptive_pressure state() const noexcept;

private:
  bool publish(bool pressure) noexcept;

  std::shared_ptr<adaptive_credit_domain> domain_;
  std::vector<credit_owner_id> owners_;
  std::vector<adaptive_capacity_slot> slots_, proposal_;
  std::vector<adaptive_capacity_input> input_;
  std::vector<std::optional<adaptive_counters>> baseline_;
  std::vector<credit_snapshot> credit_;
  std::vector<capacity_request> requests_;
  std::vector<capacity_target_entry> workers_, groups_;
  std::vector<std::size_t> floors_, shares_;
  mutable std::mutex mutex_;
  capacity_policy policy_;
  const unsigned recovery_epochs_;
  unsigned recovery_count_{};
  adaptive_pressure state_{adaptive_pressure::normal};
  std::optional<std::uint64_t> topology_;
  std::uint64_t epoch_{};
};
} // namespace sched_flow::memory::detail
