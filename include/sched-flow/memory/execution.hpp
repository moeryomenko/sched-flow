#pragma once

#include <sched-flow/execution.hpp>
#include <sched-flow/memory/resource.hpp>

#include <memory>
#include <type_traits>
#include <utility>

namespace sched_flow::memory {

struct get_memory_resource_t {
  static constexpr bool query(const forwarding_query_t &) noexcept {
    return true;
  }
  template <class Env>
    requires sched_flow::detail::has_nothrow_query<get_memory_resource_t, Env>
  auto operator()(const Env &env) const noexcept {
    return env.query(*this);
  }
};
inline constexpr get_memory_resource_t get_memory_resource{};

// Owns a resource handle; a null handle selects the process default.
struct resource_environment {
  std::shared_ptr<memory_resource> resource;
  auto query(get_memory_resource_t) const noexcept { return resource; }
  auto query(get_allocator_t) const noexcept {
    return retained_allocator<std::byte>{resource};
  }
};

// Overlay the resource on an environment. This is the explicit selection
// passed as the third argument to ext::spawn or ext::spawn_future.
template <class Env>
auto with_memory_resource(Env &&env,
                          std::shared_ptr<memory_resource> resource) {
  return execution::detail::joined_env<resource_environment, std::decay_t<Env>>{
      {std::move(resource)}, std::forward<Env>(env)};
}

template <class Sender> class resource_sender {
public:
  using sender_concept = execution::sender_t;
  resource_sender(Sender sender, std::shared_ptr<memory_resource> resource)
      : sender_(std::move(sender)), resource_(std::move(resource)) {}

  auto get_env() const noexcept {
    return execution::detail::joined_env<resource_environment,
                                         execution::env_of_t<const Sender &>>{
        {resource_}, execution::get_env(sender_)};
  }
  template <class Env>
  auto get_completion_signatures(Env &&) const noexcept
      -> execution::completion_signatures_of_t<Sender, Env> {
    return {};
  }
  template <class R>
    requires requires(Sender &&s, R &&r) {
      execution::connect(std::move(s), std::forward<R>(r));
    }
  auto connect(R &&receiver) && noexcept(noexcept(
      execution::connect(std::move(sender_), std::forward<R>(receiver)))) {
    return execution::connect(std::move(sender_), std::forward<R>(receiver));
  }
  template <class R>
    requires requires(const Sender &s, R &&r) {
      execution::connect(s, std::forward<R>(r));
    }
  auto connect(R &&receiver) const & noexcept(
      noexcept(execution::connect(sender_, std::forward<R>(receiver)))) {
    return execution::connect(sender_, std::forward<R>(receiver));
  }

private:
  Sender sender_;
  std::shared_ptr<memory_resource> resource_;
};

// Bind only sender attributes. connect/start use the original sender.
template <class Scheduler>
auto schedule_with_resource(Scheduler &&scheduler,
                            std::shared_ptr<memory_resource> resource) {
  auto sender = execution::schedule(std::forward<Scheduler>(scheduler));

  return resource_sender<decltype(sender)>{std::move(sender),
                                           std::move(resource)};
}

} // namespace sched_flow::memory
