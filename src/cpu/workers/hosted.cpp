#include "fabric.hpp"

#include <sched-flow/hosted.hpp>

#include <cstdint>
#include <memory>
#include <span>
#include <stdexcept>
#include <thread>
#include <vector>

namespace sched_flow::execution {
namespace {
namespace admission = cpu::admission;
namespace workers = cpu::workers;

struct pool_size {
  std::size_t threads;
  std::size_t capacity;
};

struct backing {
  explicit backing(pool_size size)
      : slots(size.capacity),
        cores{admission::core_state{static_cast<std::uint32_t>(size.threads)}},
        lanes(size.threads, workers::lane{0, true}) {}

  std::vector<workers::slot> slots;
  admission::core_state cores[1];
  std::vector<workers::lane> lanes;
};
} // namespace

struct fixed_thread_pool::impl {
  explicit impl(pool_size size)
      : storage(size),
        fabric(storage.slots, storage.cores, storage.lanes, {}, {},
               static_cast<std::uint32_t>(size.threads), {}, {}) {
    threads.reserve(size.threads);
    try {
      for (std::size_t index = 0; index != size.threads; ++index)
        threads.emplace_back([this, index] { fabric.run(index); });
    } catch (...) {
      join();
      throw;
    }
  }

  ~impl() { join(); }

  void join() noexcept {
    fabric.finish();
    for (auto &worker : threads) {
      if (worker.joinable())
        worker.join();
    }
  }

  backing storage;
  workers::fabric fabric;
  std::vector<std::thread> threads;
};

fixed_thread_pool::fixed_thread_pool(std::size_t workers,
                                     std::size_t capacity) {
  if (workers == 0 || workers > cpu::workers::fabric::max_lanes ||
      capacity == 0 || capacity > cpu::workers::fabric::max_slots)
    throw std::invalid_argument("invalid fixed thread pool size");
  impl_ = std::make_unique<impl>(pool_size{workers, capacity});
}

fixed_thread_pool::~fixed_thread_pool() = default;

auto fixed_thread_pool::get_scheduler() noexcept -> cpu::task_scheduler {
  return cpu::task_scheduler{*this};
}

auto fixed_thread_pool::get_vector_scheduler() noexcept
    -> cpu::vector_scheduler {
  return cpu::vector_scheduler{*this};
}

void fixed_thread_pool::finish() noexcept { impl_->fabric.finish(); }

void fixed_thread_pool::join() noexcept { impl_->join(); }

auto fixed_thread_pool::submit(detail::fixed_pool_work &work,
                               bool vector) noexcept
    -> detail::pool_publication {
  auto const result = impl_->fabric.publish(
      {{admission::service_class::normal, {}, {}},
       vector ? workers::placement::vector : workers::placement::task,
       &work,
       nullptr,
       +[](void *context, workers::outcome outcome) noexcept {
         if (outcome != workers::outcome::value)
           std::terminate();
         auto &scheduled = *static_cast<detail::fixed_pool_work *>(context);
         scheduled.complete(scheduled);
       }},
      true);
  switch (result) {
  case workers::publication::accepted:
    return detail::pool_publication::accepted;
  case workers::publication::closed:
    return detail::pool_publication::closed;
  case workers::publication::full:
    return detail::pool_publication::full;
  case workers::publication::busy:
    return detail::pool_publication::busy;
  case workers::publication::invalid:
    std::terminate();
  }
  std::terminate();
}

} // namespace sched_flow::execution
