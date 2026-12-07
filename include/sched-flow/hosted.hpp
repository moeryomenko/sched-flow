#pragma once

#include <sched-flow/execution.hpp>
#include <sched-flow/memory/worker.hpp>
#include <sched-flow/stop_token.hpp>

#include <atomic>
#include <chrono>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <memory>
#include <mutex>
#include <optional>
#include <ratio>
#include <span>
#include <type_traits>
#include <utility>

namespace sched_flow::execution {

namespace detail {

using stoppable_schedule_signatures =
    completion_signatures<set_value_t(), set_stopped_t()>;

template <class Scheduler, bool StoppedOnScheduler> struct schedule_attributes {
  Scheduler scheduler;

  Scheduler query(get_completion_scheduler_t<set_value_t>) const noexcept {
    return scheduler;
  }

  Scheduler query(get_completion_scheduler_t<set_stopped_t>) const noexcept
    requires StoppedOnScheduler
  {
    return scheduler;
  }
};

template <class Receiver>
bool schedule_stop_requested(Receiver const &receiver) noexcept {
  const auto &environment = get_env(receiver);
  const auto &token = get_stop_token(environment);

  return token.stop_requested();
}

template <class Receiver> void complete_scheduled(Receiver &receiver) noexcept {
  if (schedule_stop_requested(receiver)) {
    execution::set_stopped(std::move(receiver));
  } else {
    execution::set_value(std::move(receiver));
  }
}

// Nonthrowing synchronization for caller-owned contexts, including their
// exceptions-disabled forms. User code never runs in this critical section.
class hosted_mutex {
public:
  bool try_lock() noexcept {
    unsigned int unlocked = 0;

    return locked_.compare_exchange_strong(
        unlocked, 1, std::memory_order_acquire, std::memory_order_relaxed);
  }

  void lock() noexcept {
    while (locked_.exchange(1, std::memory_order_acquire) != 0) {
      locked_.wait(1, std::memory_order_relaxed);
    }
  }

  void unlock() noexcept {
    locked_.store(0, std::memory_order_release);
    locked_.notify_one();
  }

private:
  std::atomic<unsigned int> locked_{0};
};

struct hosted_work {
  void (*execute)(hosted_work &) noexcept;
  hosted_work *next = nullptr;
};

class hosted_queue {
public:
  [[nodiscard]] bool empty() const noexcept { return head_ == nullptr; }

  void push(hosted_work &item) noexcept {
    *tail_ = &item;
    tail_ = &item.next;
  }

  hosted_work *pop() noexcept {
    auto *item = head_;
    if (item != nullptr) {
      head_ = std::exchange(item->next, nullptr);
      if (head_ == nullptr) {
        tail_ = &head_;
      }
    }

    return item;
  }

private:
  hosted_work *head_ = nullptr;
  hosted_work **tail_ = &head_;
};

} // namespace detail

class inline_scheduler {
  template <class Receiver> class operation {
  public:
    using operation_state_concept = operation_state_t;

    template <class R>
    explicit operation(R &&receiver) noexcept
        : receiver_(std::forward<R>(receiver)) {}

    operation(operation &&) = delete;

    void start() & noexcept { execution::set_value(std::move(receiver_)); }

  private:
    Receiver receiver_;
  };

  class schedule_sender {
  public:
    using sender_concept = sender_t;
    using completion_signatures =
        execution::completion_signatures<set_value_t()>;

    constexpr auto get_env() const noexcept {
      return detail::schedule_attributes<inline_scheduler, false>{};
    }

    template <receiver_of<completion_signatures> R>
      requires std::is_nothrow_constructible_v<std::remove_cvref_t<R>, R>
    auto connect(R &&receiver) const noexcept {
      return operation<std::remove_cvref_t<R>>(std::forward<R>(receiver));
    }
  };

public:
  using scheduler_concept = scheduler_t;

  constexpr auto schedule() const noexcept { return schedule_sender{}; }
  bool operator==(const inline_scheduler &) const noexcept = default;
};

enum class manual_timer_error : std::uint8_t { invalid_deadline };

class manual_execution_context {
public:
  using clock = std::chrono::steady_clock;
  using time_point = clock::time_point;
  using duration = clock::duration;

  manual_execution_context() noexcept = default;
  manual_execution_context(manual_execution_context &&) = delete;

  ~manual_execution_context() {
    if (!ready_.empty() || timers_ != nullptr) {
      std::terminate();
    }
  }

  auto get_scheduler() noexcept { return scheduler_handle{*this}; }

  [[nodiscard]] time_point now() const noexcept {
    const std::lock_guard lock(mutex_);
    return now_;
  }

  [[nodiscard]] bool advance_to(std::same_as<time_point> auto target) noexcept {
    const std::lock_guard lock(mutex_);
    if (target < now_) {
      return false;
    }

    advance_locked(target);

    return true;
  }

  template <std::integral Rep, class Period>
    requires std::convertible_to<std::chrono::duration<Rep, Period>, duration>
  [[nodiscard]] bool
  advance_by(std::chrono::duration<Rep, Period> elapsed) noexcept {
    if (elapsed < decltype(elapsed)::zero()) {
      return false;
    }

    const auto amount = checked_delay(elapsed);
    const std::lock_guard lock(mutex_);
    if (!amount || now_ > time_point::max() - *amount) {
      return false;
    }

    advance_locked(now_ + *amount);

    return true;
  }

  bool run_one() noexcept {
    detail::hosted_work *item;
    {
      const std::lock_guard lock(mutex_);
      item = ready_.pop();
    }

    if (item == nullptr) {
      return false;
    }

    item->execute(*item);

    return true;
  }

  std::size_t run_some(std::size_t limit) noexcept {
    std::size_t count = 0;
    while (count != limit && run_one()) {
      ++count;
    }

    return count;
  }

  void run_until_idle() noexcept {
    while (run_one()) {
    }
  }

  void finish() noexcept {
    const std::lock_guard lock(mutex_);

    closed_ = true;
  }

private:
  enum class timing : std::uint8_t { ready, absolute, relative };
  enum class admission : std::uint8_t { accepted, closed, invalid_deadline };

  template <timing When>
  using schedule_offset = std::conditional_t<When == timing::relative,
                                             std::optional<duration>, duration>;

  template <std::integral Rep, class Period>
  static auto checked_delay(std::chrono::duration<Rep, Period> delay) noexcept
      -> std::optional<duration> {
    if (delay <= decltype(delay)::zero()) {
      return duration::zero();
    }

    using ticks_per_unit = std::ratio_divide<Period, duration::period>;

    static_assert(ticks_per_unit::den == 1);

    const auto units = static_cast<std::uintmax_t>(delay.count());
    const auto scale = static_cast<std::uintmax_t>(ticks_per_unit::num);
    const auto max_ticks = static_cast<std::uintmax_t>(duration::max().count());
    if (units > max_ticks / scale) {
      return std::nullopt;
    }

    return duration(static_cast<duration::rep>(units * scale));
  }

  struct timed_work : detail::hosted_work {
    time_point deadline{};
  };

  template <timing When, class Receiver> class operation : private timed_work {
  public:
    using operation_state_concept = operation_state_t;

    template <class R>
    operation(manual_execution_context &context, schedule_offset<When> offset,
              R &&receiver) noexcept
        : timed_work{{&complete}}, context_(context), offset_(offset),
          receiver_(std::forward<R>(receiver)) {}

    operation(operation &&) = delete;

    void start() & noexcept {
      switch (context_.submit<When>(*this, offset_)) {
      case admission::accepted:
        return;
      case admission::closed:
        execution::set_stopped(std::move(receiver_));

        return;
      case admission::invalid_deadline:
        if constexpr (When == timing::relative) {
          execution::set_error(std::move(receiver_),
                               manual_timer_error::invalid_deadline);
        }

        return;
      }
    }

  private:
    static void complete(detail::hosted_work &item) noexcept {
      detail::complete_scheduled(static_cast<operation &>(item).receiver_);
    }

    manual_execution_context &context_;
    schedule_offset<When> offset_;
    Receiver receiver_;
  };

  class scheduler_handle;

  template <timing When> class schedule_sender {
  public:
    using sender_concept = sender_t;
    using completion_signatures = std::conditional_t<
        When != timing::relative, detail::stoppable_schedule_signatures,
        execution::completion_signatures<set_value_t(), set_stopped_t(),
                                         set_error_t(manual_timer_error)>>;

    explicit schedule_sender(manual_execution_context &context,
                             schedule_offset<When> offset = {}) noexcept
        : context_(&context), offset_(offset) {}

    auto get_env() const noexcept {
      return detail::schedule_attributes<scheduler_handle, false>{
          scheduler_handle{*context_}};
    }

    template <receiver_of<completion_signatures> R>
      requires std::is_nothrow_constructible_v<std::remove_cvref_t<R>, R>
    auto connect(R &&receiver) const noexcept {
      return operation<When, std::remove_cvref_t<R>>(*context_, offset_,
                                                     std::forward<R>(receiver));
    }

  private:
    manual_execution_context *context_;
    schedule_offset<When> offset_;
  };

  class scheduler_handle {
  public:
    using scheduler_concept = scheduler_t;

    explicit scheduler_handle(manual_execution_context &context) noexcept
        : context_(&context) {}

    auto schedule() const noexcept {
      return schedule_sender<timing::ready>{*context_};
    }

    auto schedule_at(std::same_as<time_point> auto deadline) const noexcept {
      return schedule_sender<timing::absolute>{*context_,
                                               deadline.time_since_epoch()};
    }

    template <std::integral Rep, class Period>
      requires std::convertible_to<std::chrono::duration<Rep, Period>, duration>
    auto
    schedule_after(std::chrono::duration<Rep, Period> delay) const noexcept {
      return schedule_sender<timing::relative>{*context_, checked_delay(delay)};
    }

    bool operator==(const scheduler_handle &) const noexcept = default;

  private:
    manual_execution_context *context_;
  };

  template <timing When>
  admission submit(timed_work &item, schedule_offset<When> offset) noexcept {
    const std::lock_guard lock(mutex_);

    auto deadline = now_;
    if constexpr (When == timing::absolute) {
      deadline = time_point(offset);
    } else if constexpr (When == timing::relative) {
      if (!offset || now_ > time_point::max() - *offset) {
        return admission::invalid_deadline;
      }

      deadline = now_ + *offset;
    }
    if (closed_) {
      return admission::closed;
    }

    if (deadline <= now_) {
      ready_.push(item);
    } else {
      item.deadline = deadline;

      auto **link = &timers_;
      while (*link != nullptr && as_timed(**link).deadline <= deadline) {
        link = &(*link)->next;
      }

      item.next = std::exchange(*link, &item);
    }

    return admission::accepted;
  }

  static timed_work &as_timed(detail::hosted_work &item) noexcept {
    return static_cast<timed_work &>(item);
  }

  void advance_locked(time_point target) noexcept {
    now_ = target;
    while (timers_ != nullptr && as_timed(*timers_).deadline <= now_) {
      auto &item = *timers_;
      timers_ = std::exchange(item.next, nullptr);

      ready_.push(item);
    }
  }

  mutable detail::hosted_mutex mutex_;
  time_point now_{};
  detail::hosted_queue ready_;
  detail::hosted_work *timers_ = nullptr;
  bool closed_ = false;
};

class run_loop {
public:
  run_loop() noexcept = default;
  run_loop(run_loop &&) = delete;

  ~run_loop() {
    if (!ready_.empty() || (run_called_ && !retired_)) {
      std::terminate();
    }
  }

  auto get_scheduler() noexcept { return scheduler_handle<false>{*this}; }
  auto get_static_scheduler() noexcept { return scheduler_handle<true>{*this}; }

  void run() noexcept {
    {
      const std::lock_guard lock(mutex_);

      if (std::exchange(run_called_, true)) {
        std::terminate();
      }
    }

    while (auto *item = pop()) {
      item->execute(*item);
    }
  }

  void finish() noexcept {
    const std::lock_guard lock(mutex_);

    finishing_ = true;

    wake_driver();
  }

private:
  template <class Receiver> class operation : private detail::hosted_work {
  public:
    using operation_state_concept = operation_state_t;

    template <class R>
    operation(run_loop &loop, R &&receiver) noexcept(
        std::is_nothrow_constructible_v<Receiver, R>)
        : hosted_work{&complete}, loop_(loop),
          receiver_(std::forward<R>(receiver)) {}

    operation(operation &&) = delete;

    void start() & noexcept { loop_.submit(*this); }

  private:
    static void complete(detail::hosted_work &item) noexcept {
      detail::complete_scheduled(static_cast<operation &>(item).receiver_);
    }

    run_loop &loop_;
    Receiver receiver_;
  };

  template <bool Static> class scheduler_handle;

  template <bool Static> class schedule_sender {
  public:
    using sender_concept = sender_t;
    using completion_signatures = std::conditional_t<
        Static, detail::stoppable_schedule_signatures,
        execution::completion_signatures<
            set_value_t(), set_error_t(std::exception_ptr), set_stopped_t()>>;

    explicit schedule_sender(run_loop &loop) noexcept : loop_(&loop) {}

    auto get_env() const noexcept {
      return detail::schedule_attributes<scheduler_handle<Static>, true>{
          scheduler_handle<Static>{*loop_}};
    }

    template <receiver_of<completion_signatures> R>
      requires(!Static ||
               std::is_nothrow_constructible_v<std::remove_cvref_t<R>, R>)
    auto connect(R &&receiver) const
        noexcept(std::is_nothrow_constructible_v<std::remove_cvref_t<R>, R>) {
      return operation<std::remove_cvref_t<R>>(*loop_,
                                               std::forward<R>(receiver));
    }

  private:
    run_loop *loop_;
  };

  template <bool Static> class scheduler_handle {
  public:
    using scheduler_concept = scheduler_t;

    explicit scheduler_handle(run_loop &loop) noexcept : loop_(&loop) {}

    auto schedule() const noexcept { return schedule_sender<Static>{*loop_}; }
    bool operator==(const scheduler_handle &) const noexcept = default;

  private:
    run_loop *loop_;
  };

  void wake_driver() noexcept {
    wake_.store(1, std::memory_order_relaxed);
    wake_.notify_one();
  }

  void submit(detail::hosted_work &item) noexcept {
    const std::lock_guard lock(mutex_);

    if (retired_) {
      std::terminate();
    }

    ready_.push(item);
    wake_driver();
  }

  detail::hosted_work *pop() noexcept {
    for (;;) {
      {
        const std::lock_guard lock(mutex_);

        if (auto *item = ready_.pop()) {
          return item;
        }

        if (finishing_) {
          retired_ = true;
          return nullptr;
        }
        // Only the driver clears this flag, and only after checking both
        // wake predicates under the same lock as publication and finish.
        wake_.store(0, std::memory_order_relaxed);
      }

      wake_.wait(0, std::memory_order_relaxed);
    }
  }

  detail::hosted_mutex mutex_;
  detail::hosted_queue ready_;
  std::atomic<unsigned int> wake_{0};
  bool run_called_ = false;
  bool finishing_ = false;
  bool retired_ = false;
};

enum class fixed_pool_error : std::uint8_t { queue_full, busy };

class fixed_thread_pool;

namespace detail {
struct pool_backend;
struct fixed_pool_work {
  void (*complete)(fixed_pool_work &, bool) noexcept;
};

enum class pool_publication : std::uint8_t { accepted, closed, full, busy };

template <bool Vector> class pool_scheduler;
} // namespace detail

} // namespace sched_flow::execution

namespace sched_flow::cpu {
namespace workers {
struct work;
enum class publication : std::uint8_t;
} // namespace workers
namespace kernels {
struct capabilities;
}
namespace detail {
struct kernel_access;
}
using task_scheduler = execution::detail::pool_scheduler<false>;
using vector_scheduler = execution::detail::pool_scheduler<true>;
} // namespace sched_flow::cpu

namespace sched_flow::execution {

namespace detail {
// A borrowed hosted pool and a retained managed binding share scheduler types.
struct pool_backend {
  void *context{};
  void (*retain)(void *) noexcept {};
  void (*release)(void *) noexcept {};
  pool_publication (*submit)(void *, fixed_pool_work &, bool) noexcept {};
  cpu::kernels::capabilities (*domain)(void *) noexcept {};
  cpu::workers::publication (*publish)(void *,
                                       cpu::workers::work const &) noexcept {};
};

class pool_link {
public:
  explicit pool_link(fixed_thread_pool &pool) noexcept : pool(&pool) {}
  explicit pool_link(pool_backend &binding) noexcept : backend(&binding) {
    backend->retain(backend->context);
  }
  pool_link(pool_link const &other) noexcept
      : pool(other.pool), backend(other.backend) {
    if (backend)
      backend->retain(backend->context);
  }
  pool_link(pool_link &&other) noexcept
      : pool(other.pool), backend(std::exchange(other.backend, nullptr)) {}
  auto operator=(pool_link const &other) noexcept -> pool_link & {
    if (this != &other) {
      pool_link copy{other};

      std::swap(pool, copy.pool);
      std::swap(backend, copy.backend);
    }

    return *this;
  }
  auto operator=(pool_link &&other) noexcept -> pool_link & {
    if (this != &other) {
      pool_link moved{std::move(other)};

      std::swap(pool, moved.pool);
      std::swap(backend, moved.backend);
    }

    return *this;
  }
  ~pool_link() {
    if (backend)
      backend->release(backend->context);
  }
  bool operator==(pool_link const &) const noexcept = default;

  fixed_thread_pool *pool{};
  pool_backend *backend{};
};
} // namespace detail

enum class fixed_pool_placement : std::uint8_t { portable, pinned_vector };

class fixed_thread_pool {
public:
  fixed_thread_pool(std::size_t workers, std::size_t capacity);
  fixed_thread_pool(std::size_t workers, std::size_t capacity,
                    fixed_pool_placement placement);
  // Each resource is retained through join and must be distinct and unbound.
  // Its owner may allocate on the corresponding worker; other threads may free.
  fixed_thread_pool(
      std::size_t workers, std::size_t capacity, fixed_pool_placement placement,
      std::span<std::shared_ptr<memory::worker_resource> const> resources);
  ~fixed_thread_pool();
  fixed_thread_pool(fixed_thread_pool const &) = delete;
  auto operator=(fixed_thread_pool const &) -> fixed_thread_pool & = delete;

  [[nodiscard]] auto get_scheduler() noexcept -> cpu::task_scheduler;
  [[nodiscard]] auto get_vector_scheduler() noexcept -> cpu::vector_scheduler;
  void finish() noexcept;
  void join() noexcept;

private:
  template <bool> friend class detail::pool_scheduler;
  friend struct cpu::detail::kernel_access;
  auto submit(detail::fixed_pool_work &work, bool vector) noexcept
      -> detail::pool_publication;

  struct impl;
  std::unique_ptr<impl> impl_;
};

namespace detail {
template <bool Vector> class pool_scheduler {
  using signatures = completion_signatures<set_value_t(), set_stopped_t(),
                                           set_error_t(fixed_pool_error)>;

  template <class Receiver> class operation : private fixed_pool_work {
  public:
    using operation_state_concept = operation_state_t;

    template <class R>
    operation(pool_link const &pool, R &&receiver) noexcept
        : fixed_pool_work{&complete}, pool_(pool),
          receiver_(std::forward<R>(receiver)) {}

    operation(operation &&) = delete;

    void start() & noexcept {
      if (schedule_stop_requested(receiver_)) {
        execution::set_stopped(std::move(receiver_));
        return;
      }

      auto result = pool_publication::closed;
      if (pool_.pool)
        result = pool_.pool->submit(*this, Vector);
      else if (pool_.backend)
        result = pool_.backend->submit(pool_.backend->context, *this, Vector);
      switch (result) {
      case pool_publication::accepted:
        return;
      case pool_publication::closed:
        execution::set_stopped(std::move(receiver_));

        return;
      case pool_publication::full:
        execution::set_error(std::move(receiver_),
                             fixed_pool_error::queue_full);

        return;
      case pool_publication::busy:
        execution::set_error(std::move(receiver_), fixed_pool_error::busy);

        return;
      }
    }

  private:
    static void complete(fixed_pool_work &work, bool stopped) noexcept {
      auto &receiver = static_cast<operation &>(work).receiver_;
      if (stopped)
        execution::set_stopped(std::move(receiver));
      else
        complete_scheduled(receiver);
    }

    pool_link pool_;
    Receiver receiver_;
  };

  class schedule_sender {
  public:
    using sender_concept = sender_t;
    using completion_signatures = signatures;

    explicit schedule_sender(pool_link const &pool) noexcept : pool_(pool) {}

    auto get_env() const noexcept {
      return schedule_attributes<pool_scheduler, false>{pool_scheduler{pool_}};
    }

    template <receiver_of<signatures> R>
      requires std::is_nothrow_constructible_v<std::remove_cvref_t<R>, R>
    auto connect(R &&receiver) const noexcept {
      return operation<std::remove_cvref_t<R>>(pool_,
                                               std::forward<R>(receiver));
    }

  private:
    pool_link pool_;
  };

public:
  using scheduler_concept = scheduler_t;

  auto schedule() const noexcept { return schedule_sender{pool_}; }
  bool operator==(pool_scheduler const &) const noexcept = default;

private:
  friend class execution::fixed_thread_pool;
  friend struct cpu::detail::kernel_access;
  explicit pool_scheduler(fixed_thread_pool &pool) noexcept : pool_(pool) {}
  explicit pool_scheduler(pool_link const &pool) noexcept : pool_(pool) {}

  pool_link pool_;
};
} // namespace detail

} // namespace sched_flow::execution
