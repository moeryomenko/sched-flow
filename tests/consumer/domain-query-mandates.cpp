#include <sched-flow/execution.hpp>

namespace ex = sched_flow::execution;

struct domain {};

struct non_scheduler {
  domain query(ex::get_domain_t) const noexcept;
};

struct schedule_sender;

struct valid_scheduler {
  using scheduler_concept = ex::scheduler_t;

  schedule_sender schedule() const noexcept;
  bool operator==(const valid_scheduler &) const = default;
};

struct schedule_attributes {
  valid_scheduler
      query(ex::get_completion_scheduler_t<ex::set_value_t>) const noexcept;
};

struct schedule_sender {
  using sender_concept = ex::sender_t;

  schedule_attributes get_env() const noexcept;
};

static_assert(ex::scheduler<valid_scheduler>);

struct attributes {
#if defined(BAD_DOMAIN)
  domain query(ex::get_domain_t) const;
#elif defined(BAD_COMPLETION_SCHEDULER)
  non_scheduler
      query(ex::get_completion_scheduler_t<ex::set_error_t>) const noexcept;
#elif defined(THROWING_COMPLETION_SCHEDULER)
  valid_scheduler query(ex::get_completion_scheduler_t<ex::set_error_t>) const;
#endif
};

struct receiver_env {
#ifdef BAD_CURRENT_SCHEDULER
  non_scheduler query(ex::get_scheduler_t) const noexcept;
#endif
};

struct source {
  using sender_concept = ex::sender_t;
  using completion_signatures = ex::completion_signatures<ex::set_value_t()>;

  attributes get_env() const noexcept;
};

// The malformed query is present, even though no runtime query is performed.
using signatures = ex::completion_signatures_of_t<source, receiver_env>;
