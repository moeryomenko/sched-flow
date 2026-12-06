#include <sched-flow/ext/queue.hpp>

#include <atomic>
#include <barrier>
#include <cstdlib>
#include <exception>
#include <memory>
#include <optional>
#include <stdexcept>
#include <thread>
#include <utility>

namespace {

namespace ex = sched_flow::execution;
using sched_flow::bounded_queue;
using sched_flow::queue_delivery_cause;
using sched_flow::queue_delivery_error;
using sched_flow::queue_limits;
using sched_flow::queue_resource_error;
using sched_flow::queue_status;

void check(bool condition) {
  if (!condition)
    std::abort();
}

template <class T> struct result {
  std::optional<T> value;
  std::optional<queue_status> status;
  std::optional<queue_delivery_error> delivery;
  std::exception_ptr exception;
  bool pushed = false;
  bool stopped = false;
  bool exhausted = false;
};

template <class Scheduler> struct environment {
  Scheduler scheduler;
  sched_flow::inplace_stop_token stop;

  auto query(ex::get_scheduler_t) const noexcept { return scheduler; }
  auto query(sched_flow::get_stop_token_t) const noexcept { return stop; }
};

template <class T, class Scheduler = ex::inline_scheduler> struct receiver {
  using receiver_concept = ex::receiver_t;
  result<T> *out;
  environment<Scheduler> env{};

  auto get_env() const noexcept { return env; }
  void set_value() && noexcept { out->pushed = true; }
  void set_value(T &&value) && noexcept {
    out->value.emplace(std::move(value));
  }
  void set_error(queue_status status) && noexcept { out->status = status; }
  void set_error(queue_resource_error) && noexcept { out->exhausted = true; }
  void set_error(queue_delivery_error error) && noexcept {
    out->delivery = error;
  }
  void set_error(std::exception_ptr error) && noexcept {
    out->exception = std::move(error);
  }
  void set_stopped() && noexcept { out->stopped = true; }
};

void ordinary_api() {
  bounded_queue<int> queue(2);
  check(queue.capacity() == 2 && !queue.is_closed());
  check(queue.try_pop().error() == queue_status::empty);
  check(queue.try_emplace(1) == queue_status::success);
  check(queue.push(2));
  check(queue.try_push(3) == queue_status::full);
  queue.close();
  queue.close();
  check(queue.is_closed() && !queue.emplace(3));
  check(queue.try_push(3) == queue_status::closed);
  check(queue.try_pop() == 1 && queue.pop() == 2);
  check(!queue.pop() && queue.try_pop().error() == queue_status::closed);

  result<int> out;
  auto pop = ex::connect(queue.async_pop(), receiver<int>{&out});
  ex::start(pop);

  check(out.status == queue_status::closed && !out.stopped);
}

void direct_handoff_and_reentrant_delivery() {
  bounded_queue<int> queue(1);

  result<int> out;

  struct reentrant_receiver : receiver<int> {
    bounded_queue<int> *queue;
    void set_value(int &&value) && noexcept {
      check(queue->try_pop().error() == queue_status::empty);
      check(queue->try_push(9) == queue_status::success);

      std::move(static_cast<receiver<int> &>(*this))
          .set_value(std::move(value));
    }
  };

  auto pop = ex::connect(queue.async_pop(), reentrant_receiver{{&out}, &queue});
  ex::start(pop);

  check(queue.try_push(4) == queue_status::busy_async);

  result<int> pushed;
  auto push = ex::connect(queue.async_emplace(4), receiver<int>{&pushed});
  ex::start(push);

  check(out.value == 4 && pushed.pushed && queue.pop() == 9);
  queue.close();
}

void waiting_stop_and_close() {
  bounded_queue<int> queue(1);
  check(queue.push(1));

  sched_flow::inplace_stop_source source;

  result<int> stopped, closed;
  auto canceled = ex::connect(
      queue.async_push(2), receiver<int>{&stopped, {{}, source.get_token()}});
  auto pending = ex::connect(queue.async_push(3), receiver<int>{&closed});

  ex::start(canceled);
  ex::start(pending);

  check(queue.try_pop().error() == queue_status::busy_async);

  check(!stopped.stopped && source.request_stop() && stopped.stopped);

  queue.close();

  check(closed.status == queue_status::closed && !closed.pushed);

  check(queue.pop() == 1 && !queue.pop());
}

void buffered_fifo_and_synchronous_wakeups() {
  bounded_queue<int> queue(1);
  check(queue.push(1));

  result<int> second, third;
  auto second_push = ex::connect(queue.async_push(2), receiver<int>{&second});
  auto third_push = ex::connect(queue.async_push(3), receiver<int>{&third});

  ex::start(second_push);
  ex::start(third_push);

  check(queue.pop() == 1 && second.pushed && !third.pushed);
  check(queue.pop() == 2 && third.pushed);
  check(queue.pop() == 3);

  std::jthread producer([&] {
    for (int i = 0; i != 2000; ++i)
      check(queue.push(i));

    queue.close();
  });
  for (int i = 0; i != 2000; ++i)
    check(queue.pop() == i);

  check(!queue.pop());
}

void bounded_prestart_and_delivery() {
  bounded_queue<int> queue(1, queue_limits{1, 4096});

  ex::manual_execution_context context;
  const auto scheduler = context.get_scheduler();

  using recv = receiver<int, decltype(context.get_scheduler())>;

  result<int> delivered, refused, refused_again, after;
  {
    auto accepted =
        ex::connect(queue.async_push(7), recv{&delivered, {scheduler, {}}});
    auto rejected = ex::connect(queue.async_push(8), receiver<int>{&refused});
    ex::start(rejected);

    check(refused.exhausted && queue.try_pop().error() == queue_status::empty);

    ex::start(accepted);

    auto pending_delivery =
        ex::connect(queue.async_pop(), receiver<int>{&refused_again});
    ex::start(pending_delivery);

    check(refused_again.exhausted && !delivered.pushed);
    check(context.run_one() && delivered.pushed);
  }

  auto pop = ex::connect(queue.async_pop(), receiver<int>{&after});
  ex::start(pop);

  check(after.value == 7);

  queue.close();

  bounded_queue<int> bytes_limited(1, queue_limits{10, 1});

  result<int> too_big;
  auto rejected =
      ex::connect(bytes_limited.async_push(1), receiver<int>{&too_big});
  ex::start(rejected);

  check(too_big.exhausted &&
        bytes_limited.try_pop().error() == queue_status::empty);
  bytes_limited.close();
}

void independent_delivery_stop() {
  bounded_queue<int> queue(1);

  ex::manual_execution_context context;
  const auto scheduler = context.get_scheduler();

  using recv = receiver<int, decltype(scheduler)>;

  context.finish();

  check(queue.push(17));

  result<int> committed;
  auto pop = ex::connect(queue.async_pop(), recv{&committed, {scheduler, {}}});
  ex::start(pop);

  check(committed.delivery && committed.delivery->committed &&
        committed.delivery->cause == queue_delivery_cause::scheduler_stop &&
        !committed.stopped && !committed.value);

  queue.close();
  check(!queue.pop());

  result<int> uncommitted;
  auto closed =
      ex::connect(queue.async_pop(), recv{&uncommitted, {scheduler, {}}});
  ex::start(closed);

  check(uncommitted.delivery && !uncommitted.delivery->committed);
}

struct failure_scheduler {
  using scheduler_concept = ex::scheduler_t;
  bool reject_connection = false;
  bool operator==(const failure_scheduler &) const noexcept = default;

  struct attributes {
    bool reject_connection;
    failure_scheduler
    query(ex::get_completion_scheduler_t<ex::set_value_t>) const noexcept {
      return {reject_connection};
    }
  };

  template <class R> struct operation {
    using operation_state_concept = ex::operation_state_t;
    R receiver;

    void start() & noexcept { ex::set_error(std::move(receiver), 42); }
  };

  struct sender {
    using sender_concept = ex::sender_t;
    using completion_signatures =
        ex::completion_signatures<ex::set_value_t(), ex::set_error_t(int)>;
    bool reject_connection;
    auto get_env() const noexcept { return attributes{reject_connection}; }

    template <ex::receiver_of<completion_signatures> R>
    auto connect(R &&receiver) const {
      if (reject_connection)
        throw std::runtime_error("connect");

      return operation<std::remove_cvref_t<R>>{std::forward<R>(receiver)};
    }
  };

  auto schedule() const noexcept { return sender{reject_connection}; }
};

void connection_failure_and_undeliverable_value() {
  using payload = std::shared_ptr<int>;

  bounded_queue<payload> queue(1, {1, 4096});

  result<payload> out;

  using recv = receiver<payload, failure_scheduler>;
  try {
    (void)ex::connect(queue.async_push(std::make_shared<int>(7)),
                      recv{&out, {failure_scheduler{true}, {}}});

    check(false);
  } catch (const std::runtime_error &) {
  }

  check(queue.try_pop().error() == queue_status::empty);

  auto value = std::make_shared<int>(8);
  const std::weak_ptr lifetime = value;
  check(queue.push(std::move(value)));
  auto pop = ex::connect(queue.async_pop(), recv{&out});
  ex::start(pop);

  check(out.delivery && out.delivery->committed &&
        out.delivery->cause == queue_delivery_cause::scheduler_error);

  check(lifetime.expired() && queue.try_pop().error() == queue_status::empty);
  queue.close();
}

struct throwing_move {
  explicit throwing_move(bool *should_throw) noexcept
      : should_throw(should_throw) {}
  throwing_move(throwing_move &&other) : should_throw(other.should_throw) {
    if (*should_throw)
      throw std::runtime_error("move");
  }
  bool *should_throw;
};

void throwing_pop_consumes() {
  bool should_throw = true;

  bounded_queue<throwing_move> queue(1);

  static_assert(!noexcept(queue.async_push(std::declval<throwing_move>())));

  check(queue.emplace(&should_throw));
  try {
    (void)queue.try_pop();

    check(false);
  } catch (const std::runtime_error &) {
  }

  check(queue.try_pop().error() == queue_status::empty);
  check(queue.emplace(&should_throw));

  result<throwing_move> out;
  auto pop = ex::connect(queue.async_pop(), receiver<throwing_move>{&out});
  ex::start(pop);

  check(out.exception && !out.value);

  check(queue.try_pop().error() == queue_status::empty);
  queue.close();
}

void stop_racing_commit() {
  bounded_queue<int> queue(1);

  std::barrier phase(2);

  std::optional<sched_flow::inplace_stop_source> source;

  std::jthread peer([&] {
    for (int i = 0; i != 2000; ++i) {
      phase.arrive_and_wait();

      check(source->request_stop());

      phase.arrive_and_wait();
    }
  });
  for (int i = 0; i != 2000; ++i) {
    source.emplace();

    result<int> out;
    auto pop = ex::connect(queue.async_pop(),
                           receiver<int>{&out, {{}, source->get_token()}});
    ex::start(pop);

    phase.arrive_and_wait();

    check(queue.push(i));

    phase.arrive_and_wait();

    if (out.stopped) {
      check(!out.value && queue.pop() == i);
    } else {
      check(out.value == i && queue.try_pop().error() == queue_status::empty);
    }
  }

  peer.join();

  queue.close();
}

void cross_queue_order() {
  bounded_queue<int> first(1), second(1);

  std::barrier phase(2);

  bool read_first = false, read_second = false;

  const auto observe = [](auto &queue) {
    for (;;) {
      auto item = queue.try_pop();
      if (item)
        return true;
      if (item.error() != queue_status::busy) {
        check(item.error() == queue_status::empty);
        return false;
      }
    }
  };

  std::jthread peer([&] {
    for (int i = 0; i != 2000; ++i) {
      phase.arrive_and_wait();

      check(second.push(i));

      read_first = observe(first);

      phase.arrive_and_wait();
      phase.arrive_and_wait();
    }
  });
  for (int i = 0; i != 2000; ++i) {
    phase.arrive_and_wait();

    check(first.push(i));

    read_second = observe(second);

    phase.arrive_and_wait();

    check(read_first || read_second);
    if (!read_first)
      check(first.pop() == i);

    if (!read_second)
      check(second.pop() == i);

    phase.arrive_and_wait();
  }

  peer.join();

  first.close();

  second.close();
}

} // namespace

int main() {
  ordinary_api();

  direct_handoff_and_reentrant_delivery();

  waiting_stop_and_close();

  buffered_fifo_and_synchronous_wakeups();

  bounded_prestart_and_delivery();

  independent_delivery_stop();

  connection_failure_and_undeliverable_value();

  throwing_pop_consumes();

  stop_racing_commit();

  cross_queue_order();
}
