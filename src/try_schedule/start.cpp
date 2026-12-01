#include <sched-flow/try_schedule.hpp>

#include "abi.hpp"

namespace sched_flow::execution::detail {

static_assert(std::atomic<bool>::is_always_lock_free);
static_assert(std::atomic<signal_schedule_result>::is_always_lock_free);

void signal_schedule_operation::start() noexcept {
  if (credit_ == nullptr ||
      credit_->exchange(false, std::memory_order_relaxed)) {
    set_value(static_cast<signal_schedule_receiver &&>(receiver_));
  } else {
    set_error(static_cast<signal_schedule_receiver &&>(receiver_),
              would_block_t{});
  }
}

} // namespace sched_flow::execution::detail
