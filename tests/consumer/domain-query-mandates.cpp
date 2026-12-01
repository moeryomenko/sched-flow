#include <sched-flow/execution.hpp>

#include <memory>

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

template <class Result> struct categorized_sender {
  using sender_concept = ex::sender_t;

  struct attributes {
    Result
        query(ex::get_completion_scheduler_t<ex::set_value_t>) const noexcept;
  };
  attributes get_env() const noexcept;
};

struct valid_rvalue_scheduler {
  using scheduler_concept = ex::scheduler_t;

  categorized_sender<valid_rvalue_scheduler> schedule() && noexcept;
  bool operator==(const valid_rvalue_scheduler &) const = default;
};

struct invalid_rvalue_scheduler {
  using scheduler_concept = ex::scheduler_t;

  categorized_sender<const invalid_rvalue_scheduler &> schedule() && noexcept;
  domain query(ex::get_domain_t) const noexcept;
  bool operator==(const invalid_rvalue_scheduler &) const = default;
};

struct cycling_scheduler {
  using scheduler_concept = ex::scheduler_t;

  categorized_sender<cycling_scheduler &> schedule() && noexcept;
  categorized_sender<const cycling_scheduler &> schedule() & noexcept;
  categorized_sender<cycling_scheduler &&> schedule() const & noexcept;
  bool operator==(const cycling_scheduler &) const = default;
};

static_assert(ex::scheduler<valid_rvalue_scheduler>);
static_assert(ex::scheduler<valid_rvalue_scheduler &&>);
static_assert(!ex::scheduler<valid_rvalue_scheduler &>);
static_assert(!ex::scheduler<const valid_rvalue_scheduler &>);
static_assert(!ex::scheduler<invalid_rvalue_scheduler>);
static_assert(!ex::scheduler<invalid_rvalue_scheduler &&>);
static_assert(!ex::scheduler<const invalid_rvalue_scheduler &>);
static_assert(ex::scheduler<cycling_scheduler>);
static_assert(ex::scheduler<cycling_scheduler &>);
static_assert(ex::scheduler<const cycling_scheduler &>);
static_assert(ex::scheduler<cycling_scheduler &&>);
static_assert(ex::scheduler<const cycling_scheduler &&>);
static_assert(
    std::same_as<
        decltype(ex::get_completion_scheduler<ex::set_value_t>(
            ex::get_env(ex::schedule(std::declval<cycling_scheduler>())))),
        cycling_scheduler &>);

struct attributes {
#if defined(BAD_DOMAIN)
  domain query(ex::get_domain_t) const;
#elif defined(BAD_COMPLETION_SCHEDULER)
  non_scheduler
      query(ex::get_completion_scheduler_t<ex::set_error_t>) const noexcept;
#elif defined(THROWING_COMPLETION_SCHEDULER)
  valid_scheduler query(ex::get_completion_scheduler_t<ex::set_error_t>) const;
#elif defined(BAD_SCHEDULER_CATEGORY)
  invalid_rvalue_scheduler
      query(ex::get_completion_scheduler_t<ex::set_value_t>) const noexcept;
#elif defined(BAD_ALLOCATOR)
  std::allocator<int> query(sched_flow::get_allocator_t) const;
#elif defined(BAD_DELEGATION)
  valid_scheduler query(ex::get_delegation_scheduler_t) const;
#elif defined(BAD_STOP)
  sched_flow::never_stop_token query(sched_flow::get_stop_token_t) const;
#elif defined(BAD_STOP_RESULT)
  int query(sched_flow::get_stop_token_t) const noexcept;
#endif
};

#if defined(BAD_PROGRESS) || defined(BAD_PROGRESS_RESULT)
struct progress_scheduler : valid_scheduler {
  categorized_sender<progress_scheduler> schedule() const noexcept;
#ifdef BAD_PROGRESS
  ex::forward_progress_guarantee
      query(ex::get_forward_progress_guarantee_t) const;
#else
  int query(ex::get_forward_progress_guarantee_t) const noexcept;
#endif
};
using result =
    decltype(ex::get_forward_progress_guarantee(progress_scheduler{}));
#elif defined(BAD_FORWARDING) || defined(BAD_FORWARDING_RESULT)
struct forwarding_key : sched_flow::forwarding_query_t {
#ifdef BAD_FORWARDING
  bool query(sched_flow::forwarding_query_t) const;
#else
  int query(sched_flow::forwarding_query_t) const noexcept;
#endif
};
using result = decltype(sched_flow::forwarding_query(forwarding_key{}));
#elif defined(BAD_ENV) || defined(BAD_ENV_RESULT)
struct env_provider {
#ifdef BAD_ENV
  ex::empty_env get_env() const;
#else
  void get_env() const noexcept;
#endif
};
using result = decltype(ex::get_env(env_provider{}));
#elif defined(BAD_ALLOCATOR)
using result = decltype(sched_flow::get_allocator(attributes{}));
#elif defined(BAD_DELEGATION)
using result = decltype(ex::get_delegation_scheduler(attributes{}));
#elif defined(BAD_STOP) || defined(BAD_STOP_RESULT)
using result = decltype(sched_flow::get_stop_token(attributes{}));
#else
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
#endif
