#include "callback_retirement.hpp"
#include "fabric.hpp"

#include <array>
#include <atomic>
#include <cstdlib>
#include <optional>
#include <semaphore>
#include <thread>

namespace {
using namespace sched_flow::cpu;
using namespace std::chrono_literals;

void check(bool value) {
  if (!value)
    std::abort();
}

void refill() {
  admission::configuration_policy policy{};
  policy.root = {{10, 0, 0, 0}, {2, 0, 0, 0}};
  policy.classes[2] = policy.root;
  std::array<admission::core_state, 1> cores{admission::core_state{1}};
  std::array<workers::slot, 4> queue{};
  std::array lanes{workers::lane{0, true}};
  workers::fabric fabric(queue, cores, lanes, policy, {2, 0, 0, 0}, 1, {}, {});
  unsigned executions{};
  auto execute = +[](void *data) noexcept { ++*static_cast<unsigned *>(data); };
  auto finish = +[](void *, workers::outcome result) noexcept {
    check(result == workers::outcome::value);
  };
  unsigned vectors{};
  workers::work task{{admission::service_class::normal, {2, 0, 0, 0}, {}},
                     workers::placement::task,
                     &executions,
                     execute,
                     finish};
  workers::work vector{{admission::service_class::normal, {2, 0, 0, 0}, {}},
                       workers::placement::vector,
                       &vectors,
                       execute,
                       finish};
  check(fabric.publish(task) == workers::publication::accepted);
  check(fabric.publish(vector) == workers::publication::accepted);
  check(fabric.drive(0, admission::tick{}).progressed);
  auto wait = fabric.drive(0, admission::tick{199'999'999});
  check(!wait.progressed && wait.wake == admission::tick{200ms});
  check(fabric.drive(0, admission::tick{200'000'000}).progressed);
  check(executions == 1 && vectors == 1);
}

void native_refill() {
  admission::configuration_policy policy{};
  policy.root = {{20, 0, 0, 0}, {1, 0, 0, 0}};
  policy.classes[2] = policy.root;
  std::array<admission::core_state, 1> cores{admission::core_state{1}};
  std::array<workers::slot, 2> queue{};
  std::array lanes{workers::lane{0, true}};
  workers::fabric fabric(queue, cores, lanes, policy, {1, 0, 0, 0}, 1, {}, {});
  std::array<workers::fabric::clock::time_point, 2> times{};
  auto execute = +[](void *data) noexcept {
    *static_cast<workers::fabric::clock::time_point *>(data) =
        workers::fabric::clock::now();
  };
  auto complete = +[](void *, workers::outcome result) noexcept {
    check(result == workers::outcome::value);
  };
  for (auto &time : times) {
    auto view = &time == &times[0] ? workers::placement::task
                                   : workers::placement::vector;
    check(fabric.publish({{admission::service_class::normal, {1, 0, 0, 0}, {}},
                          view,
                          &time,
                          execute,
                          complete}) == workers::publication::accepted);
  }
  auto start = workers::fabric::clock::now();
  fabric.finish();
  std::thread driver([&] { fabric.run(0); });
  driver.join();
  check(times[0] >= start);
  check(times[1] - start >= 50ms);
}

struct event {
  unsigned id;
  std::span<unsigned> order;
  unsigned *count;
  workers::outcome result{workers::outcome::rejected};

  auto work(admission::service_class cls,
            workers::placement placement = workers::placement::task) noexcept
      -> workers::work {
    return {{cls, {}, {}},
            placement,
            this,
            nullptr,
            +[](void *context, workers::outcome result) noexcept {
              auto &entry = *static_cast<event *>(context);
              entry.result = result;
              entry.order[(*entry.count)++] = entry.id;
            }};
  }
};

void weighted_deadline_and_control() {
  using enum admission::service_class;
  std::array<admission::core_state, 1> cores{admission::core_state{1}};
  std::array<workers::slot, 6> queue{};
  std::array lanes{workers::lane{0, true}};
  workers::service_policy service{{2, 1, 1, 1, 1, 1}, admission::tick{1s}, 16};
  workers::fabric fabric(queue, cores, lanes, {}, {}, 1, service, {});
  std::array<unsigned, 6> order{};
  unsigned count{};
  std::array events{event{0, order, &count}, event{1, order, &count},
                    event{2, order, &count}, event{3, order, &count},
                    event{4, order, &count}, event{5, order, &count}};
  auto dependency = events[0].work(critical);
  dependency.ready = false;
  dependency.plan.deadline = 1ms;
  auto priority = events[1].work(critical);
  priority.priority = 1;
  auto due = events[2].work(critical, workers::placement::vector);
  due.plan.deadline = 10ms;
  check(fabric.publish(dependency) == workers::publication::accepted);
  check(fabric.publish(priority) == workers::publication::accepted);
  check(fabric.publish(due) == workers::publication::accepted);
  check(fabric.publish(events[3].work(critical)) ==
        workers::publication::accepted);
  check(fabric.publish(events[4].work(interactive)) ==
        workers::publication::accepted);
  check(fabric.publish(events[5].work(interactive)) ==
        workers::publication::accepted);
  check(fabric.publish(dependency) == workers::publication::full);
  for (auto time : {0ms, 0ms, 0ms, 0ms, 1ms})
    check(fabric.drive(0, admission::tick{time}).progressed);
  check((order == std::array<unsigned, 6>{2, 1, 4, 3, 0, 0}));
  check(events[0].result == workers::outcome::expired);
  check(fabric.stop(&events[5]));
  fabric.finish();
  check(fabric.publish(dependency) == workers::publication::closed);
  check(fabric.drive(0, admission::tick{1ms}).retired);
  check(events[5].result == workers::outcome::stopped);
  check(count == 6);
}

void accumulation() {
  using enum admission::service_class;
  admission::configuration_policy policy{};
  policy.root = {{10, 0, 0, 0}, {2, 0, 0, 0}};
  policy.classes[2] = policy.root;
  std::array<admission::core_state, 1> cores{admission::core_state{1}};
  std::array<workers::slot, 4> queue{};
  std::array lanes{workers::lane{0, true}};
  workers::service_policy service;
  service.bypass = 1;
  workers::fabric fabric(queue, cores, lanes, policy, {2, 0, 0, 0}, 1, service,
                         {});
  std::array<unsigned, 4> order{};
  unsigned count{};
  event drain{0, order, &count}, large{1, order, &count},
      small{2, order, &count}, unrelated{3, order, &count};
  auto consume = drain.work(normal);
  consume.plan.charge[0] = 2;
  check(fabric.publish(consume) == workers::publication::accepted);
  check(fabric.drive(0, {}).progressed);
  auto hungry = large.work(normal, workers::placement::vector);
  hungry.plan.charge[0] = 2;
  check(fabric.publish(hungry) == workers::publication::accepted);
  auto competing = small.work(normal);
  competing.plan.charge[0] = 1;
  check(fabric.publish(competing) == workers::publication::accepted);
  check(fabric.publish(unrelated.work(interactive)) ==
        workers::publication::accepted);
  check(fabric.drive(0, {}).progressed);
  auto wait = fabric.drive(0, admission::tick{100ms});
  check(!wait.progressed && wait.wake == admission::tick{200ms});
  check(fabric.drive(0, admission::tick{200ms}).progressed);
  check(fabric.drive(0, admission::tick{300ms}).progressed);
  check((order == std::array<unsigned, 4>{0, 3, 1, 2}));
}

void local_selection_and_steal() {
  using enum admission::service_class;
  std::array<admission::core_state, 2> cores{admission::core_state{1},
                                             admission::core_state{1}};
  std::array<workers::slot, 2> queue{};
  std::array lanes{workers::lane{0, false}, workers::lane{1, true}};
  workers::fabric fabric(queue, cores, lanes, {}, {}, 1, {}, {});
  std::array<unsigned, 3> order{};
  unsigned count{};
  event remote{0, order, &count}, local{1, order, &count},
      vector{2, order, &count};
  check(fabric.publish(remote.work(normal)) == workers::publication::accepted);
  check(fabric.publish(local.work(normal)) == workers::publication::accepted);
  check(fabric.drive(1, {}).progressed);
  check(fabric.drive(1, {}).progressed);
  check(fabric.publish(vector.work(normal, workers::placement::vector)) ==
        workers::publication::accepted);
  check(!fabric.drive(0, {}).progressed);
  check(fabric.drive(1, {}).progressed);
  check((order == std::array<unsigned, 3>{1, 0, 2}));
}

void permit_turn_and_retirement() {
  using enum admission::service_class;
  std::array<admission::core_state, 2> cores{admission::core_state{1},
                                             admission::core_state{1}};
  std::array<workers::slot, 3> queue{};
  std::array lanes{workers::lane{0, false}, workers::lane{1, true},
                   workers::lane{0, false}};
  workers::service_policy service;
  service.age = 1ns;
  workers::fabric fabric(queue, cores, lanes, {}, {}, 1, service, {});
  std::array<unsigned, 2> order{};
  unsigned count{};
  std::binary_semaphore running(0), proceed(0);
  struct active_entry {
    std::binary_semaphore &running;
    std::binary_semaphore &proceed;
  } active{running, proceed};
  workers::work blocking{{normal, {}, {}},
                         workers::placement::task,
                         &active,
                         +[](void *context) noexcept {
                           auto &entry = *static_cast<active_entry *>(context);
                           entry.running.release();
                           entry.proceed.acquire();
                         },
                         +[](void *, workers::outcome result) noexcept {
                           check(result == workers::outcome::value);
                         }};
  check(fabric.publish(blocking) == workers::publication::accepted);
  std::thread driver([&] { check(fabric.drive(0, {}).progressed); });
  running.acquire();
  event older{1, order, &count}, younger{2, order, &count};
  auto vector = older.work(normal, workers::placement::vector);
  check(fabric.publish(vector) == workers::publication::accepted);
  check(!fabric.drive(1, admission::tick{1ns}).progressed);

  using sched_flow::control::callback_retirement_service;
  using sched_flow::control::operation_control;
  callback_retirement_service<128, alignof(std::max_align_t)> retirement(1);
  using reservation_type = decltype(retirement)::reservation;
  auto reservation = retirement.try_reserve();
  check(reservation.has_value());
  sched_flow::inplace_stop_source source;
  reservation->register_callback(source.get_token(),
                                 {nullptr, +[](void *) noexcept {}});
  struct cancelled_entry {
    reservation_type &reservation;
    bool completed{};
  } cancelled{*reservation};
  workers::work cancelled_work{
      {normal, {}, {}},
      workers::placement::task,
      &cancelled,
      nullptr,
      +[](void *context, workers::outcome result) noexcept {
        check(result == workers::outcome::stopped);
        static_cast<cancelled_entry *>(context)->completed = true;
      }};
  cancelled_work.retire =
      +[](void *context, operation_control::drain_ref &&ack) noexcept {
        std::move(static_cast<cancelled_entry *>(context)->reservation)
            .retire(std::move(ack));
      };
  check(fabric.publish(cancelled_work) == workers::publication::accepted);
  check(fabric.stop(&cancelled));
  check(fabric.drive(1, admission::tick{1ns}).progressed);
  while (!cancelled.completed) {
    static_cast<void>(fabric.drive(1, admission::tick{1ns}));
    std::this_thread::yield();
  }
  check(fabric.publish(younger.work(critical)) ==
        workers::publication::accepted);
  proceed.release();
  driver.join();
  check(!fabric.drive(2, admission::tick{1ns}).progressed);
  check(fabric.drive(1, admission::tick{1ns}).progressed);
  check(fabric.drive(2, admission::tick{1ns}).progressed);
  check((order == std::array<unsigned, 2>{1, 2}));
}
} // namespace

int main() {
  refill();
  native_refill();
  weighted_deadline_and_control();
  accumulation();
  local_selection_and_steal();
  permit_turn_and_retirement();
}
