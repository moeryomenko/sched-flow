#include <sched-flow/ext/queue.hpp>

#include <array>
#include <cstddef>
#include <cstdlib>
#include <optional>
#include <span>

namespace erased_test {
extern bool fail_ordinary_allocation;
}

namespace {

void check(bool condition) {
  if (!condition)
    std::abort();
}

namespace ex = sched_flow::execution;
using sched_flow::bounded_queue;
using sched_flow::queue_delivery_error;
using sched_flow::queue_resource_error;
using sched_flow::queue_status;
using sched_flow::queue_storage_error;

struct fixture {
  int item = 0;
  bool exhausted = false;
  bool pushed = false;
};

struct env {
  ex::inline_scheduler query(ex::get_scheduler_t) const noexcept { return {}; }
};

struct receiver {
  using receiver_concept = ex::receiver_t;
  fixture *out;
  std::optional<ex::static_operation> *self = nullptr;

  env get_env() const noexcept { return {}; }
  void set_value() && noexcept { out->pushed = true; }
  void set_value(int value) && noexcept {
    if (self != nullptr)
      self->reset();

    out->item = value;
  }
  void set_error(queue_status) && noexcept { std::abort(); }
  void set_error(queue_delivery_error) && noexcept { std::abort(); }
  void set_error(queue_resource_error) && noexcept { out->exhausted = true; }
  void set_stopped() && noexcept { std::abort(); }
};

} // namespace

int main() {
  erased_test::fail_ordinary_allocation = true;

  static_assert(!ex::detail::execution_exceptions);

  static_assert(!std::is_constructible_v<bounded_queue<int>, std::size_t>);

  check(bounded_queue<int>::try_from_storage({}).error() ==
        queue_storage_error::empty);

  std::array<std::optional<int>, 1> elements{7};
  check(bounded_queue<int>::try_from_storage(elements).error() ==
        queue_storage_error::occupied);
  elements[0].reset();
  {
    auto queue = bounded_queue<int>::try_from_storage(elements, {1, 4096});
    check(queue.has_value());

    fixture received, rejected;

    auto pop = queue->async_pop();

    static_assert(!ex::sender_to<decltype(pop), receiver>);

    constexpr auto pop_layout =
        *ex::static_connection_requirements<decltype(pop), receiver>();

    alignas(pop_layout.alignment) std::array<std::byte, pop_layout.bytes>
        pop_memory;
    ex::static_operation_storage short_storage{
        std::span{pop_memory}.first(pop_layout.bytes - 1)};
    check(ex::try_prepare_static_connection(short_storage, std::move(pop),
                                            receiver{&received})
              .error() == ex::static_storage_error::short_backing);

    ex::static_operation_storage pop_storage(pop_memory);

    std::optional<ex::static_operation> operation;

    auto prepared = ex::try_prepare_static_connection(
        pop_storage, std::move(pop), receiver{&received});
    check(prepared.has_value());
    operation.emplace(std::move(*prepared));

    auto push = queue->async_push(10);

    constexpr auto push_layout =
        *ex::static_connection_requirements<decltype(push), receiver>();

    alignas(push_layout.alignment) std::array<std::byte, push_layout.bytes>
        push_memory;
    ex::static_operation_storage push_storage(push_memory);
    auto refused = ex::try_prepare_static_connection(
        push_storage, std::move(push), receiver{&rejected});
    check(refused.has_value());
    ex::start(*refused);

    check(rejected.exhausted && !rejected.pushed);

    refused->reset();

    ex::start(*operation);

    check(queue->try_push(11) == queue_status::busy_async);
    check(queue->push(11) && received.item == 11);

    operation.reset();

    check(pop_storage.idle() && push_storage.idle());
    auto pop_self = ex::try_prepare_static_connection(
        pop_storage, queue->async_pop(), receiver{&received, &operation});
    check(pop_self.has_value());
    operation.emplace(std::move(*pop_self));
    ex::start(*operation);
    check(queue->push(12) && received.item == 12 && !operation &&
          pop_storage.idle());
    check(queue->try_push(13) == queue_status::success);
    queue->close();
  }

  check(!elements[0]);
}
