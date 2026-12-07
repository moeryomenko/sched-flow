#include <sched-flow/ext/scope.hpp>
#include <sched-flow/hosted.hpp>
#include <sched-flow/memory/execution.hpp>

#include <cstdlib>
#include <memory>
#include <type_traits>
#include <utility>

namespace ex = sched_flow::execution;
namespace ext = sched_flow::ext;
namespace mem = sched_flow::memory;

struct counts {
  int allocations{};
  int releases{};
};
struct counting_resource final : mem::memory_resource {
  explicit counting_resource(counts &value) : value(value) {}
  void *try_allocate(std::size_t n, std::size_t a,
                     mem::allocation_properties p) noexcept override {
    ++value.allocations;
    return backing.try_allocate(n, a, p);
  }
  void deallocate(void *p, std::size_t n, std::size_t a) noexcept override {
    ++value.releases;
    backing.deallocate(p, n, a);
  }
  bool is_equal(const mem::memory_resource &other) const noexcept override {
    return this == &other;
  }
  counts &value;
  mem::system_resource backing;
};

void check(bool value) {
  if (!value)
    std::abort();
}

struct join_receiver {
  using receiver_concept = ex::receiver_t;
  bool *done;
  struct env {
    ex::inline_scheduler query(ex::get_scheduler_t) const noexcept {
      return {};
    }
  };
  env get_env() const noexcept { return {}; }
  void set_value() && noexcept { *done = true; }
  void set_error(ext::scope_join_error) && noexcept { std::abort(); }
};

struct stopped_receiver {
  using receiver_concept = ex::receiver_t;
  int *result;
  sched_flow::inplace_stop_token token;
  struct env {
    sched_flow::inplace_stop_token token;
    auto query(sched_flow::get_stop_token_t) const noexcept { return token; }
  };
  env get_env() const noexcept { return {token}; }
  void set_value() && noexcept { *result = 1; }
  void set_stopped() && noexcept { *result = 2; }
  template <class E> void set_error(E &&) && noexcept { *result = 3; }
};

template <class Scheduler>
void check_cancel(const Scheduler &scheduler,
                  std::shared_ptr<mem::memory_resource> resource) {
  sched_flow::inplace_stop_source source;
  check(source.request_stop());

  int result = 0;
  auto sender = mem::schedule_with_resource(scheduler, std::move(resource));
  check(ex::get_completion_scheduler<ex::set_value_t>(ex::get_env(sender)) ==
        scheduler);
  auto state = ex::connect(std::move(sender),
                           stopped_receiver{&result, source.get_token()});
  ex::start(state);
  check(result == 2);
}

void check_fixed_lifetime() {
  std::weak_ptr<mem::scheduler_resource> retained;
  {
    auto futures = [&] {
      ex::fixed_thread_pool pool{2, 4};

      ext::simple_counting_scope scope;

      auto resource = mem::make_scheduler_resource();
      retained = resource;
      auto task = ext::spawn_future(
          scope.get_token(),
          mem::schedule_with_resource(pool.get_scheduler(), resource));
      auto vector = ext::spawn_future(
          scope.get_token(),
          mem::schedule_with_resource(pool.get_vector_scheduler(), resource));
      check(task.has_value() && vector.has_value());

      resource.reset();

      pool.finish();
      pool.join();

      bool done = false;
      auto joined = ex::connect(scope.join(), join_receiver{&done});
      ex::start(joined);

      check(done);

      return std::pair{std::move(*task), std::move(*vector)};
    }();
    check(!retained.expired());
  }

  check(retained.expired());
}

int main() {
  check_fixed_lifetime();

  ex::fixed_thread_pool pool{1, 2};
  check_cancel(pool.get_scheduler(), {});
  check_cancel(pool.get_vector_scheduler(), {});
  pool.finish();
  pool.join();

  counts scheduler_count, environment_count, explicit_count;
  auto scheduler = std::make_shared<counting_resource>(scheduler_count);

  auto environment = std::make_shared<counting_resource>(environment_count);

  auto explicit_resource = std::make_shared<counting_resource>(explicit_count);

  ex::manual_execution_context queue;

  ext::simple_counting_scope scope;

  auto make_sender = [&] {
    return mem::schedule_with_resource(queue.get_scheduler(), scheduler);
  };

  using original = decltype(ex::schedule(queue.get_scheduler()));

  using bound = decltype(make_sender());

  static_assert(std::same_as<ex::completion_signatures_of_t<original>,
                             ex::completion_signatures_of_t<bound>>);

  auto first = ext::spawn(scope.get_token(), make_sender());
  check(first && scheduler_count.allocations == 1);

  auto second = ext::spawn(scope.get_token(), make_sender(),
                           mem::resource_environment{environment});
  check(second && environment_count.allocations == 1 &&
        scheduler_count.allocations == 1);

  auto third = ext::spawn(
      scope.get_token(), make_sender(),
      mem::with_memory_resource(mem::resource_environment{environment},
                                explicit_resource));
  check(third && explicit_count.allocations == 1 &&
        environment_count.allocations == 1);

  std::weak_ptr<mem::memory_resource> retained = scheduler;
  scheduler.reset();

  check(!retained.expired());

  check(queue.run_one());
  check(queue.run_one());
  check(queue.run_one());

  check(retained.expired());

  bool done = false;
  auto joined = ex::connect(scope.join(), join_receiver{&done});
  ex::start(joined);

  check(done);

  check(scheduler_count.releases == 1 && environment_count.releases == 1 &&
        explicit_count.releases == 1);
}
