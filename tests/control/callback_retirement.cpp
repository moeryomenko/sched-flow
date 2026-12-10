#include "callback_retirement.hpp"

#include <array>
#include <atomic>
#include <barrier>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <latch>
#include <memory>
#include <optional>
#include <source_location>
#include <thread>
#include <utility>

namespace {

using sched_flow::inplace_stop_source;
using sched_flow::inplace_stop_token;
using sched_flow::control::admission;
using sched_flow::control::callback_retirement_service;
using sched_flow::control::operation_control;
using sched_flow::control::progress;
using sched_flow::control::stop_notification;

[[noreturn]] void fail(std::source_location where) {
  std::fprintf(stderr, "%s:%u: callback retirement check failed\n",
               where.file_name(), static_cast<unsigned>(where.line()));
  std::abort();
}

void check(bool condition,
           std::source_location where = std::source_location::current()) {
  if (!condition)
    fail(where);
}

template <class T>
T &require(std::optional<T> &value,
           std::source_location where = std::source_location::current()) {
  if (!value)
    fail(where);
  return *value;
}

struct callback_probe {
  std::latch entered{1};
  std::latch resume{1};
  std::latch deregistering{1};
  bool returned{};
  bool destroyed{};

  static void invoke(void *context) noexcept {
    auto &self = *static_cast<callback_probe *>(context);
    self.entered.count_down();
    self.resume.wait();
    self.returned = true;
  }
};

struct observed_token {
  template <class Fn> class callback_type {
  public:
    callback_type(observed_token token, Fn invoke)
        : after_{*token.probe}, callback_(token.token, invoke) {}

    ~callback_type() { after_.probe.deregistering.count_down(); }

  private:
    struct after_deregistration {
      callback_probe &probe;
      ~after_deregistration() { probe.destroyed = true; }
    };

    after_deregistration after_;
    sched_flow::inplace_stop_callback<Fn> callback_;
  };

  bool stop_requested() const noexcept { return token.stop_requested(); }
  bool stop_possible() const noexcept { return token.stop_possible(); }
  bool operator==(const observed_token &) const = default;

  inplace_stop_token token;
  callback_probe *probe;
};

struct operation {
  std::shared_ptr<inplace_stop_source> source =
      std::make_shared<inplace_stop_source>();
  std::atomic<unsigned> finalizer_wakes{};
  unsigned deliveries{};
  operation_control control;

  explicit operation(unsigned capacity = 1)
      : control({this, &signal}, {this, &deliver}, capacity) {}

  static void signal(void *context, progress event) noexcept {
    auto &self = *static_cast<operation *>(context);
    if (event == progress::finalizer) {
      self.finalizer_wakes.fetch_add(1, std::memory_order_release);
      self.finalizer_wakes.notify_one();
    }
  }

  static void deliver(void *context) noexcept {
    auto &self = *static_cast<operation *>(context);
    self.source.reset();
    ++self.deliveries;
  }
};

using observed_callback = observed_token::callback_type<stop_notification>;
using service_type = callback_retirement_service<sizeof(observed_callback),
                                                 alignof(observed_callback)>;

void paused_callback(bool reject_publication) {
  callback_probe probe;
  operation f{reject_publication ? 0U : 1U};
  service_type service{1};
  auto retirement = service.try_reserve();
  require(retirement)
      .register_callback(observed_token{f.source->get_token(), &probe},
                         stop_notification{&probe, &callback_probe::invoke});

  // The stop caller independently owns the source until request_stop returns.
  std::jthread stopper([source = f.source] { check(source->request_stop()); });
  probe.entered.wait();
  check(!service.try_reserve());

  // Keep the management worker and its only pending slot occupied throughout
  // teardown. This pending slot and the application queue have no role in RET.
  std::latch management_busy{1};
  std::latch release_management{1};
  std::jthread management([&] {
    management_busy.count_down();
    release_management.wait();
  });
  management_busy.wait();
  operation management_queue{1};
  auto management_entry = management_queue.control.try_publish();
  check(management_entry.status() == admission::accepted);
  check(management_queue.control.try_publish().status() == admission::full);
  operation application_queue{1};
  auto queued = application_queue.control.try_publish();
  check(queued.status() == admission::accepted);
  check(application_queue.control.try_publish().status() == admission::full);

  auto publish = f.control.try_publish();
  check(publish.status() ==
        (reject_publication ? admission::full : admission::accepted));
  std::move(publish).retire();
  f.control.seal();
  auto drain = f.control.try_take_drain();
  std::move(require(retirement)).retire(std::move(require(drain)));

  // This owner continues while a separate lane is inside deregistration.
  probe.deregistering.wait();
  check(!service.try_reserve());
  check(!f.control.try_take_finalizer() && f.finalizer_wakes == 0);
  check(application_queue.control.try_publish().status() == admission::full);
  check(management_queue.control.try_publish().status() == admission::full);
  check(f.source && f.deliveries == 0);

  operation unrelated;
  unrelated.control.seal();
  auto unrelated_drain = unrelated.control.try_take_drain();
  std::move(require(unrelated_drain)).complete();
  auto unrelated_terminal = unrelated.control.try_take_finalizer();
  std::move(require(unrelated_terminal)).deliver();
  check(unrelated.deliveries == 1 && f.deliveries == 0);

  probe.resume.count_down();
  f.finalizer_wakes.wait(0, std::memory_order_acquire);
  auto terminal = f.control.try_take_finalizer();
  check(probe.returned && probe.destroyed);
  check(service.try_reserve().has_value());
  std::move(require(terminal)).deliver();
  check(f.deliveries == 1 && !f.source && !f.control.try_take_finalizer());
  release_management.count_down();
}

void immediate_stop_and_unused_capacity() {
  operation f{1};
  unsigned notifications{};
  service_type service{1};
  check(service.try_reserve().has_value()); // unused reservation returns credit
  check(f.source->request_stop());
  auto retirement = service.try_reserve();
  require(retirement)
      .register_callback(
          f.source->get_token(),
          stop_notification{&notifications, +[](void *context) noexcept {
                              ++*static_cast<unsigned *>(context);
                            }});
  check(notifications == 1);
  f.control.seal();
  auto drain = f.control.try_take_drain();
  std::move(require(retirement)).retire(std::move(require(drain)));
  f.finalizer_wakes.wait(0, std::memory_order_acquire);
  auto terminal = f.control.try_take_finalizer();
  std::move(require(terminal)).deliver();
  check(notifications == 1 && f.deliveries == 1);
}

void concurrent_retirement_of_pending_callbacks() {
  constexpr std::size_t count = 4;
  std::array<operation, count> operations;
  service_type service{count};
  std::barrier start{static_cast<std::ptrdiff_t>(count + 1)};
  std::array<std::jthread, count> owners;
  for (std::size_t i = 0; i < count; ++i) {
    auto retirement = service.try_reserve();
    auto &f = operations[i];
    require(retirement)
        .register_callback(
            f.source->get_token(),
            stop_notification{nullptr, +[](void *) noexcept { check(false); }});
    owners[i] = std::jthread(
        [&f, &start, retirement = std::move(require(retirement))]() mutable {
          start.arrive_and_wait();
          f.control.seal();
          auto drain = f.control.try_take_drain();
          std::move(retirement).retire(std::move(require(drain)));
        });
  }
  check(!service.try_reserve());
  start.arrive_and_wait();
  for (auto &f : operations) {
    f.finalizer_wakes.wait(0, std::memory_order_acquire);
    auto terminal = f.control.try_take_finalizer();
    // Request on a formerly registered source before releasing its last owner.
    // A surviving registration would invoke the failure thunk.
    check(f.source->request_stop());
    std::move(require(terminal)).deliver();
    check(f.deliveries == 1 && f.finalizer_wakes == 1 && !f.source);
  }
}

void external_driver_notifications() {
  operation f;
  service_type::static_backing backing;
  service_type service{backing};
  auto retirement = service.try_reserve();
  const stop_notification notify{nullptr,
                                 +[](void *) noexcept { check(false); }};
  require(retirement).register_callback(f.source->get_token(), notify);

  f.control.seal();
  auto drain = f.control.try_take_drain();
  std::move(require(retirement)).retire(std::move(require(drain)));

  std::latch idle{1};
  std::jthread driver([&] {
    service.wait_for_work();
    check(service.drive_one());
    check(!service.drive_one());
    idle.count_down();
    service.wait_for_work();
  });
  idle.wait();
  service.wake_driver();
  driver.join();

  check(f.finalizer_wakes == 1 && f.source->request_stop());
  auto terminal = f.control.try_take_finalizer();
  std::move(require(terminal)).deliver();
  check(f.deliveries == 1);
}

} // namespace

int main() {
  paused_callback(false);
  paused_callback(true);
  immediate_stop_and_unused_capacity();
  external_driver_notifications();
  for (unsigned round = 0; round < 32; ++round)
    concurrent_retirement_of_pending_callbacks();
}
