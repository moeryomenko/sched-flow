#include "operation_control.hpp"

#include <array>
#include <atomic>
#include <barrier>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <optional>
#include <source_location>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace {

using sched_flow::control::admission;
using sched_flow::control::operation_control;
using sched_flow::control::progress;

[[noreturn]] void fail(std::source_location where) {
  std::fprintf(stderr, "%s:%u: operation-control check failed\n",
               where.file_name(), static_cast<unsigned>(where.line()));
  std::abort();
}

void check(bool condition,
           std::source_location where = std::source_location::current()) {
  if (!condition)
    fail(where);
}

template <class Token>
Token &&take(std::optional<Token> &token,
             std::source_location where = std::source_location::current()) {
  if (!token)
    fail(where);
  return std::move(*token);
}

struct fixture {
  std::atomic<unsigned> drain_wakes{};
  std::atomic<unsigned> terminal_wakes{};
  // Distinct storage models receiver destruction of the public operation.
  std::unique_ptr<int> public_state = std::make_unique<int>(42);
  unsigned deliveries{};
  int published{};
  int settled{};
  operation_control control;

  explicit fixture(unsigned limit = operation_control::max_capacity)
      : control({this, &notify}, {this, &complete}, limit) {}

  static void notify(void *context, progress ready) noexcept {
    auto &self = *static_cast<fixture *>(context);
    auto &wakes =
        ready == progress::drain ? self.drain_wakes : self.terminal_wakes;
    wakes.fetch_add(1, std::memory_order_release);
    wakes.notify_one();
  }

  static void complete(void *context) noexcept {
    auto &self = *static_cast<fixture *>(context);
    check(self.public_state && *self.public_state == 42);
    self.public_state.reset();
    ++self.deliveries;
    self.control.seal();
    check(self.control.try_publish().status() == admission::sealed);
    check(!self.control.try_take_drain());
    check(!self.control.try_take_finalizer());
  }
};

// Enumerate full orders of the small actors, then replay each order against the
// production primitive. False means that the order violates an actor's input
// dependency (e.g. service before a notification or dequeue before exposure).
enum class step : std::uint8_t {
  acquire,
  expose,
  retire,
  reserve,
  abandon,
  dequeue,
  admin,
  release,
  seal,
  drain,
  cleanup,
  deliver
};

using trace = std::array<step, 12>;

bool valid(const trace &path, std::size_t length) {
  bool sealed = false;
  bool publishing = false;
  bool reserving = false;
  bool exposed = false;
  for (std::size_t i = 0; i < length; ++i) {
    switch (path[i]) {
    case step::acquire:
      publishing = !sealed;
      break;
    case step::expose:
      exposed = publishing;
      break;
    case step::retire:
      publishing = false;
      break;
    case step::reserve:
      reserving = !sealed;
      break;
    case step::abandon:
      reserving = false;
      break;
    case step::seal:
      sealed = true;
      break;
    case step::dequeue:
      if (!exposed)
        return false;
      break;
    case step::drain:
      if (publishing || reserving)
        return false;
      break;
    default:
      break;
    }
  }
  return true;
}

void replay(const trace &path, std::size_t length) {
  fixture f;
  std::optional<operation_control::publisher> publisher;
  std::optional<operation_control::publisher> reservation;
  std::optional<operation_control::work_ref> in_queue;
  std::optional<operation_control::work_ref> in_worker;
  std::optional<operation_control::work_ref> in_admin;
  std::optional<operation_control::drain_ref> drain;
  bool sealed = false;
  bool cleanup_complete = false;
  bool accepted = false;
  bool acquiring = false;
  bool reserving = false;
  bool work_live = false;
  bool exposed = false;
  for (std::size_t i = 0; i < length; ++i) {
    switch (path[i]) {
    case step::acquire: {
      auto result = f.control.try_publish();
      accepted = !sealed;
      acquiring = accepted;
      check(result.status() ==
            (accepted ? admission::accepted : admission::sealed));
      if (accepted)
        publisher.emplace(std::move(result));
      break;
    }
    case step::expose:
      if (accepted) {
        work_live = exposed = true;
        f.published = 7;
        in_queue.emplace(publisher->take_work());
      }
      break;
    case step::retire:
      acquiring = false;
      publisher.reset();
      break;
    case step::reserve: {
      auto result = f.control.try_publish();
      reserving = !sealed;
      check(result.status() ==
            (reserving ? admission::accepted : admission::sealed));
      if (reserving)
        reservation.emplace(std::move(result));
      break;
    }
    case step::abandon:
      reserving = false;
      reservation.reset();
      break;
    case step::dequeue:
      check(in_queue.has_value() && f.published == 7);
      in_worker.emplace(std::move(*in_queue));
      in_queue.reset();
      break;
    case step::admin:
      in_admin.emplace(std::move(*in_worker));
      in_worker.reset();
      break;
    case step::release:
      work_live = false;
      f.settled = 9;
      in_admin.reset();
      break;
    case step::seal:
      f.control.seal();
      f.control.seal();
      sealed = true;
      break;
    case step::drain:
      if (auto elected = f.control.try_take_drain())
        drain.emplace(std::move(*elected));
      check(drain.has_value() && !f.control.try_take_drain());
      check(!exposed || f.published == 7);
      break;
    case step::cleanup:
      cleanup_complete = true;
      std::move(*drain).complete();
      drain.reset();
      break;
    case step::deliver:
      check(!acquiring && !reserving && cleanup_complete && !work_live);
      if (auto elected = f.control.try_take_finalizer()) {
        check(!f.control.try_take_finalizer());
        std::move(*elected).deliver();
      }
      check(f.deliveries == 1 && !f.public_state);
      break;
    }
    check(f.drain_wakes ==
          static_cast<unsigned>(sealed && !acquiring && !reserving));
    check(f.terminal_wakes ==
          static_cast<unsigned>(cleanup_complete && !work_live));
    if (f.drain_wakes == 0)
      check(!f.control.try_take_drain());
    if (f.terminal_wakes == 0)
      check(!f.control.try_take_finalizer());
  }
}

void enumerate(trace &path, std::size_t size, std::string_view actors,
               std::array<std::size_t, 4> &positions, unsigned &schedules) {
  constexpr std::array scripts{
      std::array{step::acquire, step::expose, step::retire},
      std::array{step::dequeue, step::admin, step::release},
      std::array{step::seal, step::drain, step::cleanup},
      std::array{step::reserve, step::abandon, step::abandon},
  };
  bool done = true;
  for (char actor : actors) {
    const auto index = static_cast<std::size_t>(actor - '0');
    const auto count = index == 3 ? 2U : 3U;
    if (positions[index] == count)
      continue;
    done = false;
    path[size] = scripts[index][positions[index]++];
    enumerate(path, size + 1, actors, positions, schedules);
    --positions[index];
  }
  if (done) {
    path[size] = step::deliver;
    if (valid(path, size + 1)) {
      replay(path, size + 1);
      ++schedules;
    }
  }
}

void capacity() {
  // The logical cap can be made small without changing the packed encoding.
  fixture f{2};
  auto &bounded = f.control;
  {
    auto a = bounded.try_publish();
    auto b = bounded.try_publish();
    check(a.status() == admission::accepted &&
          b.status() == admission::accepted);
    check(bounded.try_publish().status() == admission::full);
    auto work = a.take_work();
    bounded.seal();
    check(bounded.try_publish().status() == admission::sealed);
    check(!bounded.try_take_drain());
  }
  auto drain = bounded.try_take_drain();
  take(drain).complete();
  auto finalizer = bounded.try_take_finalizer();
  take(finalizer).deliver();
}

void encoding_capacity() {
  fixture f;
  std::vector<operation_control::publisher> publishers;
  publishers.reserve(operation_control::max_capacity);
  for (unsigned i = 0; i < operation_control::max_capacity; ++i) {
    auto publisher = f.control.try_publish();
    check(publisher.status() == admission::accepted);
    publishers.emplace_back(std::move(publisher));
  }
  check(f.control.try_publish().status() == admission::full);
  std::vector<operation_control::work_ref> work;
  work.reserve(publishers.size());
  for (auto &publisher : publishers)
    work.emplace_back(publisher.take_work());
  publishers.clear();
  check(f.control.try_publish().status() == admission::full);
  work.clear();
  for (unsigned i = 0; i < operation_control::max_capacity; ++i) {
    auto publisher = f.control.try_publish();
    check(publisher.status() == admission::accepted);
    auto retired = publisher.take_work();
    publishers.emplace_back(std::move(publisher));
  }
  check(f.control.try_publish().status() == admission::full);
  f.control.seal();
  check(f.drain_wakes == 0);
  publishers.clear();
  check(f.drain_wakes == 1);
  auto drain = f.control.try_take_drain();
  take(drain).complete();
  check(f.terminal_wakes == 1);
  auto terminal = f.control.try_take_finalizer();
  take(terminal).deliver();
}

void interleavings() {
  unsigned schedules = 0;
  trace path{};
  std::array<std::size_t, 4> positions{};
  enumerate(path, 0, "0123", positions, schedules);
  enumerate(path, 0, "23", positions, schedules);
  check(schedules > 100);
  std::printf("Replayed %u legal small-state interleavings\n", schedules);
  capacity();
  encoding_capacity();
}

void admission_race() {
  for (unsigned round = 0; round < 128; ++round) {
    fixture f;
    std::barrier start{3};
    std::jthread producer([&] {
      start.arrive_and_wait();
      auto publisher = f.control.try_publish();
      if (publisher.status() == admission::accepted)
        f.published = 7;
      else
        check(publisher.status() == admission::contended ||
              publisher.status() == admission::sealed);
    });
    std::jthread closer([&] {
      start.arrive_and_wait();
      f.control.seal();
    });
    start.arrive_and_wait();
    f.drain_wakes.wait(0, std::memory_order_acquire);
    auto drain = f.control.try_take_drain();
    check(drain.has_value() && (f.published == 0 || f.published == 7));
    take(drain).complete();
    std::barrier claim{2};
    std::atomic<unsigned> winners{};
    const auto deliver = [&] {
      claim.arrive_and_wait();
      if (auto ticket = f.control.try_take_finalizer()) {
        ++winners;
        std::move(*ticket).deliver();
      }
    };
    std::jthread second_dispatcher(deliver);
    deliver();
    second_dispatcher.join();
    check(winners == 1 && f.deliveries == 1 && f.terminal_wakes == 1);
  }
}

void detached_finalizer() {
  std::unique_ptr<operation_control> owner;
  owner = std::make_unique<operation_control>(
      operation_control::notification{nullptr,
                                      +[](void *, progress) noexcept {}},
      operation_control::completion{
          &owner, +[](void *context) noexcept {
            static_cast<std::unique_ptr<operation_control> *>(context)->reset();
          }});
  owner->seal();
  auto drain = owner->try_take_drain();
  take(drain).complete();
  auto ticket = owner->try_take_finalizer();
  take(ticket).deliver();
  check(!owner);
}

void races() {
  for (unsigned round = 0; round < 256; ++round) {
    fixture f;
    auto publisher = f.control.try_publish();
    check(publisher.status() == admission::accepted);
    std::barrier start{4};
    std::atomic<bool> queue_ready{};
    std::optional<operation_control::work_ref> queue;
    std::jthread producer([publisher = std::move(publisher), &f, &start, &queue,
                           &queue_ready]() mutable {
      start.arrive_and_wait();
      f.published = 7;
      queue.emplace(publisher.take_work());
      queue_ready.store(true, std::memory_order_release);
      queue_ready.notify_one();
      std::move(publisher).retire();
    });
    std::jthread worker([&] {
      start.arrive_and_wait();
      queue_ready.wait(false, std::memory_order_acquire);
      auto executing = std::move(*queue);
      queue.reset();
      check(f.published == 7);
      auto reserved_admin = std::move(executing);
      f.settled = 9;
    });
    std::jthread closing([&] {
      start.arrive_and_wait();
      f.control.seal();
      f.drain_wakes.wait(0, std::memory_order_acquire);
      auto drain = f.control.try_take_drain();
      check(drain.has_value() && f.published == 7);
      std::move(*drain).complete();
    });
    start.arrive_and_wait();
    f.terminal_wakes.wait(0, std::memory_order_acquire);
    auto terminal = f.control.try_take_finalizer();
    check(terminal.has_value() && f.settled == 9);
    take(terminal).deliver();
    check(f.drain_wakes == 1 && f.terminal_wakes == 1 && f.deliveries == 1);
  }
  admission_race();
  detached_finalizer();
}

} // namespace

int main(int argc, char **argv) {
  check(argc == 2);
  const std::string_view mode = argv[1];
  if (mode == "interleavings")
    interleavings();
  else {
    check(mode == "races");
    races();
  }
}
