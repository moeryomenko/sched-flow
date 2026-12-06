#include "owner_cycle.hpp"

#include <array>
#include <atomic>
#include <cstdlib>
#include <latch>
#include <optional>
#include <thread>
#include <vector>

namespace {
using namespace sched_flow::io::uring;

void check(bool value) {
  if (!value) {
    std::abort();
  }
}

void record_value(void *context) noexcept {
  ++*static_cast<unsigned *>(context);
}

void ordered_batches() {
  mailbox commands{3};

  unsigned first_calls = 0;

  unsigned second_calls = 0;

  unsigned third_calls = 0;

  command first{record_value, &first_calls};

  command second{record_value, &second_calls};

  command third{record_value, &third_calls};

  check(commands.reserve());
  check(commands.reserve());
  commands.publish(first);
  commands.publish(second);
  check(commands.service_one());
  check(commands.service_one());

  check(first_calls == 0 && second_calls == 0);

  check(commands.service_one());

  check(first_calls == 1 && second_calls == 0);

  check(commands.reserve());
  commands.publish(third);
  commands.seal();
  check(!commands.reserve() && !commands.drained());
  check(commands.service_one());

  check(second_calls == 1 && third_calls == 0);

  check(commands.service_one());

  check(third_calls == 0);

  check(commands.service_one());
  check(third_calls == 1 && commands.drained());
}

void publications_do_not_wait_for_reservations() {
  mailbox commands{2};

  std::atomic<bool> reserved{false};

  std::atomic<bool> release_first{false};

  unsigned first_calls = 0;

  unsigned second_calls = 0;

  command first{record_value, &first_calls};

  command second{record_value, &second_calls};

  std::jthread producer{[&] {
    check(commands.reserve());

    reserved.store(true, std::memory_order_release);
    reserved.notify_one();

    release_first.wait(false, std::memory_order_acquire);

    commands.publish(first);
  }};
  reserved.wait(false, std::memory_order_acquire);

  check(commands.reserve());
  check(!commands.reserve());
  commands.publish(second);
  check(commands.service_one());
  check(commands.service_one());
  check(!commands.service_one());

  check(second_calls == 1 && first_calls == 0);

  commands.seal();
  check(!commands.drained());

  release_first.store(true, std::memory_order_release);
  release_first.notify_one();

  producer.join();

  check(commands.service_one());
  check(commands.service_one());
  check(first_calls == 1 && commands.drained());
}

void continuous_work_visits_every_phase() {
  std::vector<phase> phases;
  for (int i = 0; i != 3; ++i) {
    run_cycle({2, 1, 3, 1, 2, 4, 1}, [&](phase current) {
      phases.push_back(current);
      return true;
    });
  }

  constexpr std::array turn{
      phase::control,   phase::control,   phase::commands,  phase::cq,
      phase::cq,        phase::cq,        phase::deadlines, phase::returns,
      phase::returns,   phase::admission, phase::admission, phase::admission,
      phase::admission, phase::submit,    phase::getevents, phase::delivery};

  check(phases.size() == 3 * turn.size());
  for (std::size_t i = 0; i != phases.size(); ++i) {
    check(phases[i] == turn[i % turn.size()]);
  }
}

void publication_never_disappears_at_park() {
  // The old wake CQE already owns one drain. Insert the new producer's
  // marker and write at every boundary of clear / drain / arm / recheck.
  constexpr unsigned transitions = 4;
  for (unsigned mark = 0; mark <= transitions; ++mark) {
    for (unsigned write = mark; write <= transitions; ++write) {
      park_notification notification;

      bool readable = true;

      bool work_visible = false;

      bool poll = false;

      bool stay_active = false;

      for (unsigned boundary = 0; boundary <= transitions; ++boundary) {
        if (boundary == mark) {
          notification.publish();
        }
        if (boundary == write) {
          readable = true;
        }
        switch (boundary) {
        case 0:
          work_visible = notification.take();

          break;
        case 1:
          readable = false;

          break;
        case 2:
          poll = true;

          break;
        case 3:
          stay_active = notification.take() || work_visible;

          break;
        default:
          break;
        }
      }

      check(stay_active || (poll && readable));
      if (!readable) {
        check(!notification.take()); // The drained write cannot spin the owner.
      }
    }
  }
}

void seal_waits_for_an_independent_publisher() {
  publication_gate notifier{1};
  check(notifier.try_acquire());
  notifier.seal();
  check(!notifier.try_acquire() && !notifier.drained());
  notifier.release();
  check(notifier.drained());
}

void concurrent_producers_keep_their_publication_order() {
  struct message {
    unsigned *next;
    unsigned sequence;
  };

  constexpr auto adopt = [](void *context) noexcept {
    const auto &published = *static_cast<const message *>(context);

    check(*published.next == published.sequence);
    ++*published.next;
  };

  constexpr unsigned producers = 4;

  constexpr unsigned per_producer = 256;

  mailbox commands{16};

  std::array<unsigned, producers> next{};

  std::array<std::array<message, per_producer>, producers> messages{};

  std::array<std::array<std::optional<command>, per_producer>, producers>
      records{};

  std::latch go{1};

  std::array<std::jthread, producers> publishers;
  for (unsigned producer = 0; producer != producers; ++producer) {
    publishers[producer] = std::jthread{[&, producer] {
      go.wait();

      for (unsigned sequence = 0; sequence != per_producer; ++sequence) {
        while (!commands.reserve()) {
          std::this_thread::yield();
        }

        auto &message = messages[producer][sequence];
        message = {&next[producer], sequence};
        auto &record = records[producer][sequence].emplace(adopt, &message);

        commands.publish(record);
      }
    }};
  }

  go.count_down();

  unsigned units = 0;
  while (units != 2 * producers * per_producer) {
    if (commands.service_one()) {
      ++units;
    } else {
      std::this_thread::yield();
    }
  }

  for (auto &publisher : publishers) {
    publisher.join();
  }

  commands.seal();
  check(commands.drained());

  for (auto adopted : next) {
    check(adopted == per_producer);
  }
}
} // namespace

int main() {
  ordered_batches();

  publications_do_not_wait_for_reservations();

  continuous_work_visits_every_phase();

  publication_never_disappears_at_park();

  seal_waits_for_an_independent_publisher();

  concurrent_producers_keep_their_publication_order();
}
