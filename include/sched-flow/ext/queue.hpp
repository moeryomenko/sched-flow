#pragma once

#include <sched-flow/hosted.hpp>
#include <sched-flow/static-connect.hpp>

#include <atomic>
#include <cassert>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <expected>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <stdexcept>
#include <type_traits>
#include <utility>

namespace sched_flow {

enum class queue_status : std::uint8_t {
  success,
  empty,
  full,
  closed,
  busy,
  busy_async
};

enum class queue_resource_error : std::uint8_t { exhausted };
enum class queue_storage_error : std::uint8_t { empty, occupied };
enum class queue_delivery_cause : std::uint8_t {
  scheduler_error,
  scheduler_stop
};

struct queue_delivery_error {
  bool committed;
  queue_delivery_cause cause;
};

struct queue_limits {
  std::size_t operations = 64;
  std::size_t bytes = std::size_t{64} * 1024;
};

namespace detail {

// Each deposit, claim and state observation has a point in the same SC
// order, including for different queues, different T, and application SC
// atomics. Per-queue locking makes ring order agree with that order.
inline std::atomic_flag queue_order;

inline void queue_order_point() noexcept {
  (void)queue_order.test_and_set(std::memory_order_seq_cst);
}

template <class T, class... Args>
concept queue_constructible = std::constructible_from<T, Args...> &&
                              (execution::detail::execution_exceptions ||
                               std::is_nothrow_constructible_v<T, Args...>);

enum class queue_outcome : std::uint8_t { value, closed, stopped, exception };
enum class queue_phase : std::uint8_t { initial, waiting, ready };

template <class T> T &queue_value(std::optional<T> &slot) noexcept {
  assert(slot);
  return *slot;
}

template <class T> struct queue_waiter {
  void (*deliver)(queue_waiter &) noexcept;
  bool push;
  std::optional<T> payload;
  std::exception_ptr exception;
  queue_waiter *next = nullptr;
  queue_waiter **previous_link = nullptr;
  queue_phase phase = queue_phase::initial;
  queue_outcome outcome = queue_outcome::value;
  bool stop_seen = false;
  bool committed = false;

  explicit queue_waiter(void (*dispatch)(queue_waiter &) noexcept,
                        bool inserting) noexcept
      : deliver(dispatch), push(inserting) {}

  bool move_to(std::optional<T> &destination, T &value) noexcept {
    if constexpr (std::is_nothrow_move_constructible_v<T>) {
      destination.emplace(std::move(value));
    } else {
      try {
        destination.emplace(std::move(value));
      } catch (...) {
        exception = std::current_exception();
        return false;
      }
    }
    return true;
  }
};

template <class T> class queue_waiters {
  using node = queue_waiter<T>;

public:
  queue_waiters() = default;
  queue_waiters(queue_waiters &&) = delete;

  node *front() const noexcept { return head_; }

  void append(node &item) noexcept {
    item.previous_link = tail_;
    *tail_ = &item;
    tail_ = &item.next;
  }

  void remove(node &item) noexcept {
    *item.previous_link = item.next;
    if (item.next != nullptr)
      item.next->previous_link = item.previous_link;
    else
      tail_ = item.previous_link;
    item.previous_link = nullptr;
    item.next = nullptr;
  }

private:
  node *head_ = nullptr;
  node **tail_ = &head_;
};

// Construct before taking the queue lock. The lock is destroyed first, even
// during unwinding. Remove each item before calling code that may destroy it.
template <class T> class queue_delivery_batch : public queue_waiters<T> {
public:
  ~queue_delivery_batch() {
    while (auto *item = this->front()) {
      this->remove(*item);
      item->deliver(*item);
    }
  }
};

struct queue_pushless {};
struct queue_mask_stop {
  never_stop_token query(get_stop_token_t) const noexcept { return {}; }
};

namespace qex = execution;
namespace qops = execution::detail;

template <class Env>
using queue_schedule =
    decltype(qex::schedule(qex::get_scheduler(std::declval<const Env &>())));

template <class Env>
using queue_delivery_env =
    qops::joined_env<queue_mask_stop, qops::forwarding_env<Env>>;

struct queue_cancel {
  void *state;
  void (*cancel)(void *) noexcept;
  void operator()() const noexcept { cancel(state); }
};

template <class Env>
using queue_callback = stop_callback_for_t<stop_token_of_t<Env>, queue_cancel>;

template <class Env>
concept queue_scheduler_env =
    qops::routed_sender<queue_schedule<Env>, queue_delivery_env<Env>> &&
    std::is_nothrow_constructible_v<queue_callback<Env>, stop_token_of_t<Env>,
                                    queue_cancel> &&
    std::is_nothrow_destructible_v<queue_callback<Env>> &&
    (qops::execution_exceptions || qops::static_storage_env<Env>) &&
    (!qops::static_storage_env<Env> ||
     (qops::nothrow_routed_sender<queue_schedule<Env>,
                                  queue_delivery_env<Env>> &&
      noexcept(
          qex::schedule(qex::get_scheduler(std::declval<const Env &>())))));

template <class T, bool Push>
using queue_signatures = qops::with_capture_error<
    qex::completion_signatures<
        std::conditional_t<Push, qex::set_value_t(), qex::set_value_t(T)>,
        qex::set_error_t(queue_status), qex::set_error_t(queue_resource_error),
        qex::set_error_t(queue_delivery_error), qex::set_stopped_t()>,
    std::is_nothrow_move_constructible_v<T>>;

template <class T, class R, bool Push> struct queue_operation_state;
template <class T, bool Push> struct queue_sender;
template <class State, class R, bool Static> class queue_operation;

} // namespace detail

template <class T>
  requires std::is_object_v<T> && std::same_as<T, std::remove_cv_t<T>> &&
           detail::queue_constructible<T, T>
class bounded_queue {
  using waiter = detail::queue_waiter<T>;
  using batch = detail::queue_delivery_batch<T>;
  using outcome = detail::queue_outcome;
  using phase = detail::queue_phase;

  class borrowed_storage {
    friend class bounded_queue;
    explicit borrowed_storage() noexcept = default;
  };

public:
  using value_type = T;

  explicit bounded_queue(std::size_t capacity, queue_limits limits = {})
    requires execution::detail::execution_exceptions
      : owned_(allocate(capacity)), slots_(owned_.get(), capacity),
        limits_(limits) {}

  // The token is private; only try_from_storage can bind borrowed slots.
  bounded_queue(borrowed_storage, std::span<std::optional<T>> slots,
                queue_limits limits) noexcept
      : slots_(slots), limits_(limits) {}

  [[nodiscard]] static std::expected<bounded_queue, queue_storage_error>
  try_from_storage(std::span<std::optional<T>> slots,
                   queue_limits limits = {}) noexcept {
    if (slots.empty())
      return std::unexpected(queue_storage_error::empty);
    for (const auto &slot : slots) {
      if (slot)
        return std::unexpected(queue_storage_error::occupied);
    }
    return std::expected<bounded_queue, queue_storage_error>(
        std::in_place, borrowed_storage{}, slots, limits);
  }

  bounded_queue(bounded_queue &&) = delete;

  ~bounded_queue() {
    if (!closed_ || async_operations_ != 0 || waiters_.front() != nullptr)
      std::terminate();
    for (auto &slot : slots_)
      slot.reset();
  }

  [[nodiscard]] std::size_t capacity() const noexcept { return slots_.size(); }

  [[nodiscard]] bool is_closed() const noexcept {
    const std::lock_guard lock(mutex_);
    detail::queue_order_point();
    return closed_;
  }

  void close() noexcept {
    batch delivery;
    const std::lock_guard lock(mutex_);
    detail::queue_order_point();
    closed_ = true;
    while (auto *item = waiters_.front())
      ready(*item, outcome::closed, delivery);
    publish_readiness();
  }

  bool push(const T &value)
    requires detail::queue_constructible<T, const T &>
  {
    return emplace(value);
  }

  bool push(T &&value) { return emplace(std::move(value)); }

  template <class... Args>
    requires detail::queue_constructible<T, Args...>
  bool emplace(Args &&...args) {
    batch delivery;
    std::unique_lock lock(mutex_);
    while (!closed_ && size_ == capacity())
      wait_for_change(lock);
    if (closed_) {
      detail::queue_order_point();
      return false;
    }
    if (auto *consumer = waiters_.front()) {
      // When insertion can proceed, any queued async operation is a pop.
      consumer->payload.emplace(std::forward<Args>(args)...);
      handoff(*consumer, delivery);
    } else {
      back_slot().emplace(std::forward<Args>(args)...);
      deposit();
    }
    return true;
  }

  queue_status
  try_push(const T &value) noexcept(std::is_nothrow_copy_constructible_v<T>)
    requires detail::queue_constructible<T, const T &>
  {
    return try_emplace(value);
  }

  queue_status
  try_push(T &&value) noexcept(std::is_nothrow_move_constructible_v<T>) {
    return try_emplace(std::move(value));
  }

  template <class... Args>
    requires detail::queue_constructible<T, Args...>
  queue_status try_emplace(Args &&...args) noexcept(
      std::is_nothrow_constructible_v<T, Args...>) {
    const std::unique_lock lock(mutex_, std::try_to_lock);
    if (!lock)
      return queue_status::busy;
    if (closed_ || size_ == capacity() || waiters_.front() != nullptr) {
      detail::queue_order_point();
      if (closed_)
        return queue_status::closed;
      return size_ == capacity() ? queue_status::full
                                 : queue_status::busy_async;
    }
    back_slot().emplace(std::forward<Args>(args)...);
    deposit();
    return queue_status::success;
  }

  [[nodiscard]] std::optional<T> pop() {
    batch delivery;
    std::unique_lock lock(mutex_);
    while (!closed_ && size_ == 0)
      wait_for_change(lock);
    detail::queue_order_point();
    if (size_ == 0)
      return std::nullopt;
    // Both successful construction and unwinding retire the claimed element.
    const pop_retirement item{*this, delivery};
    return std::optional<T>(std::in_place,
                            std::move(detail::queue_value(slots_[head_])));
  }

  [[nodiscard]] std::expected<T, queue_status>
  try_pop() noexcept(std::is_nothrow_move_constructible_v<T>) {
    batch delivery;
    const std::unique_lock lock(mutex_, std::try_to_lock);
    if (!lock)
      return std::unexpected(queue_status::busy);
    detail::queue_order_point();
    if (size_ == 0)
      return std::unexpected(closed_ ? queue_status::closed
                                     : queue_status::empty);
    if (waiters_.front() != nullptr)
      return std::unexpected(queue_status::busy_async);
    const pop_retirement item{*this, delivery};
    return std::expected<T, queue_status>(
        std::in_place, std::move(detail::queue_value(slots_[head_])));
  }

  auto async_pop() noexcept;

  auto
  async_push(const T &value) noexcept(std::is_nothrow_copy_constructible_v<T>)
    requires detail::queue_constructible<T, const T &>
  {
    return async_emplace(value);
  }

  auto async_push(T &&value) noexcept(std::is_nothrow_move_constructible_v<T>) {
    return async_emplace(std::move(value));
  }

  template <class... Args>
    requires detail::queue_constructible<T, Args...>
  auto async_emplace(Args &&...args) noexcept(
      std::is_nothrow_constructible_v<T, Args...>);

private:
  template <class U, class R, bool Push>
  friend struct detail::queue_operation_state;
  template <class U, bool Push> friend struct detail::queue_sender;
  template <class State, class R, bool Static>
  friend class detail::queue_operation;

  class reservation {
  public:
    reservation(bounded_queue &queue, std::size_t bytes) noexcept
        : queue_(&queue), bytes_(bytes) {}
    reservation(reservation &&other) noexcept
        : queue_(std::exchange(other.queue_, nullptr)), bytes_(other.bytes_) {}
    ~reservation() {
      if (queue_ != nullptr) {
        const std::lock_guard lock(queue_->mutex_);
        queue_->async_bytes_ -= bytes_;
        --queue_->async_operations_;
      }
    }

  private:
    bounded_queue *queue_;
    std::size_t bytes_;
  };

  struct pop_retirement {
    bounded_queue &queue;
    batch &delivery;
    ~pop_retirement() { queue.retire_pop(delivery); }
  };

  static auto allocate(std::size_t capacity)
    requires execution::detail::execution_exceptions
  {
    if (capacity == 0)
      throw std::invalid_argument("bounded_queue capacity must be positive");
    return std::make_unique<std::optional<T>[]>(capacity);
  }

  std::optional<reservation> reserve(std::size_t bytes) noexcept {
    const std::lock_guard lock(mutex_);
    if (async_operations_ == limits_.operations ||
        bytes > limits_.bytes - async_bytes_)
      return std::nullopt;
    async_bytes_ += bytes;
    ++async_operations_;
    return std::optional<reservation>(std::in_place, *this, bytes);
  }

  std::optional<T> &back_slot() noexcept { return slots_[tail_]; }

  void publish_readiness() noexcept {
    // Only predicates matter to sleepers. A transition that returns to the
    // same state before a waiter wakes leaves it with nothing to do.
    const unsigned int state = closed_
                                   ? readable | writable
                                   : ((size_ == 0 ? 0U : readable) |
                                      (size_ == capacity() ? 0U : writable));
    if (state != readiness_.load(std::memory_order_relaxed)) {
      readiness_.store(state, std::memory_order_release);
      readiness_.notify_all();
    }
  }

  void wait_for_change(
      std::unique_lock<execution::detail::hosted_mutex> &lock) noexcept {
    const auto old = readiness_.load(std::memory_order_relaxed);
    lock.unlock();
    readiness_.wait(old, std::memory_order_acquire);
    lock.lock();
  }

  void deposit() noexcept {
    detail::queue_order_point();
    tail_ = (tail_ + 1) % capacity();
    ++size_;
    publish_readiness();
  }

  void ready(waiter &item, outcome result, batch &delivery) noexcept {
    if (item.phase == phase::waiting)
      waiters_.remove(item);
    item.phase = phase::ready;
    item.outcome = result;
    delivery.append(item);
  }

  void handoff(waiter &consumer, batch &delivery) noexcept {
    detail::queue_order_point(); // deposit
    detail::queue_order_point(); // claim
    consumer.committed = true;
    ready(consumer, outcome::value, delivery);
  }

  void retire_pop(batch &delivery) noexcept {
    slots_[head_].reset();
    head_ = (head_ + 1) % capacity();
    --size_;
    // A pop from the ring can only expose queued producers. Refill from the
    // oldest one whose construction succeeds, before releasing the slot.
    while (auto *producer = waiters_.front()) {
      if (insert(*producer, delivery))
        break;
    }
    publish_readiness();
  }

  bool insert(waiter &producer, batch &delivery) noexcept {
    if (waiters_.front() != nullptr && !waiters_.front()->push) {
      auto &consumer = *waiters_.front();
      if (producer.move_to(consumer.payload,
                           detail::queue_value(producer.payload))) {
        handoff(consumer, delivery);
        producer.committed = true;
      }
    } else if (producer.move_to(back_slot(),
                                detail::queue_value(producer.payload))) {
      deposit();
      producer.committed = true;
    }
    ready(producer, producer.committed ? outcome::value : outcome::exception,
          delivery);
    return producer.committed;
  }

  void publish(waiter &item) noexcept {
    batch delivery;
    const std::lock_guard lock(mutex_);
    if (item.stop_seen) {
      ready(item, outcome::stopped, delivery);
    } else if (closed_ && (item.push || size_ == 0)) {
      detail::queue_order_point();
      ready(item, outcome::closed, delivery);
    } else if (item.push && size_ < capacity()) {
      insert(item, delivery);
    } else if (!item.push && size_ != 0) {
      detail::queue_order_point();
      item.committed = true;
      const auto moved =
          item.move_to(item.payload, detail::queue_value(slots_[head_]));
      retire_pop(delivery);
      ready(item, moved ? outcome::value : outcome::exception, delivery);
    } else {
      item.phase = phase::waiting;
      waiters_.append(item);
    }
  }

  void cancel(waiter &item) noexcept {
    batch delivery;
    const std::lock_guard lock(mutex_);
    if (item.phase == phase::initial)
      item.stop_seen = true;
    else if (item.phase == phase::waiting)
      ready(item, outcome::stopped, delivery);
  }

  const std::unique_ptr<std::optional<T>[]> owned_;
  const std::span<std::optional<T>> slots_;
  const queue_limits limits_;
  mutable execution::detail::hosted_mutex mutex_;
  static constexpr unsigned int readable = 1U;
  static constexpr unsigned int writable = 2U;
  std::atomic<unsigned int> readiness_{writable};
  detail::queue_waiters<T> waiters_;
  std::size_t head_ = 0;
  std::size_t tail_ = 0;
  std::size_t size_ = 0;
  std::size_t async_operations_ = 0;
  std::size_t async_bytes_ = 0;
  bool closed_ = false;
};

namespace detail {

template <class T, class R, bool Push>
struct queue_operation_state
    : qops::child_control_lifetime<queue_operation_state<T, R, Push>,
                                   qops::static_storage_env<qex::env_of_t<R>>>,
      bounded_queue<T>::reservation,
      queue_waiter<T> {
  using queue_type = bounded_queue<T>;
  using reservation = typename queue_type::reservation;
  using env = qex::env_of_t<R>;
  using schedule = queue_schedule<env>;
  using target = qops::input_receiver_t<schedule, queue_delivery_env<env>>;
  using target_operation = qex::connect_result_t<schedule, target>;
  using capture_type = std::conditional_t<Push, T, queue_pushless>;
  static constexpr auto nested_storage =
      qops::operation_storage<target_operation>::value;

  template <class Receiver>
  queue_operation_state(
      queue_type &owner, reservation slot, capture_type &&capture,
      Receiver
          &&downstream) noexcept(std::is_nothrow_constructible_v<R, Receiver> &&
                                 (!Push ||
                                  std::is_nothrow_move_constructible_v<T>) &&
                                 qops::nothrow_routed_sender<
                                     schedule, queue_delivery_env<env>> &&
                                 noexcept(qex::schedule(qex::get_scheduler(
                                     std::declval<const env &>()))))
      : reservation(std::move(slot)), queue_waiter<T>(&dispatch, Push),
        queue(owner), receiver(std::forward<Receiver>(downstream)),
        child(qex::connect(
            qex::schedule(qex::get_scheduler(qex::get_env(receiver))),
            target{this,
                   &target::template routes_for<queue_operation_state>})) {
    if constexpr (Push)
      this->payload.emplace(std::move(capture));
  }

  auto child_env() const noexcept -> queue_delivery_env<env> {
    return {{}, {qex::get_env(receiver)}};
  }

  void start() noexcept {
    callback.emplace(get_stop_token(qex::get_env(receiver)),
                     queue_cancel{this, [](void *state) noexcept {
                                    auto &self =
                                        *static_cast<queue_operation_state *>(
                                            state);
                                    self.queue.cancel(self);
                                  }});
    queue.publish(*this);
  }

  static void dispatch(queue_waiter<T> &item) noexcept {
    auto &self = static_cast<queue_operation_state &>(item);
    [[maybe_unused]] auto active = self.pin();
    // Synchronize with a racing stop notification before user delivery. No
    // queue lock is held, and the stop callback can deregister itself.
    self.callback.reset();
    if constexpr (Push)
      self.payload.reset();
    qex::start(self.child);
  }

  template <class Channel, class... Args> void finish(Args &&...) noexcept {
    [[maybe_unused]] auto active = this->pin();
    if constexpr (std::same_as<Channel, qex::set_value_t>) {
      switch (this->outcome) {
      case queue_outcome::closed:
        qex::set_error(std::move(receiver), queue_status::closed);
        break;
      case queue_outcome::stopped:
        qex::set_stopped(std::move(receiver));
        break;
      case queue_outcome::exception:
        if constexpr (!std::is_nothrow_move_constructible_v<T>)
          qex::set_error(std::move(receiver), std::move(this->exception));
        else
          std::terminate();
        break;
      case queue_outcome::value:
        if constexpr (Push)
          qex::set_value(std::move(receiver));
        else
          qex::set_value(std::move(receiver),
                         std::move(queue_value(this->payload)));
        break;
      }
    } else {
      this->payload.reset();
      qex::set_error(
          std::move(receiver),
          queue_delivery_error{this->committed,
                               std::same_as<Channel, qex::set_stopped_t>
                                   ? queue_delivery_cause::scheduler_stop
                                   : queue_delivery_cause::scheduler_error});
    }
  }

  queue_type &queue;
  R receiver;
  std::optional<queue_callback<env>> callback;
  target_operation child;
};

template <class State, class R, bool Static> class queue_operation {
  using active_operation =
      std::conditional_t<Static, qops::static_state_operation<State>,
                         qops::retained_operation<State>>;

public:
  using operation_state_concept = qex::operation_state_t;
  static constexpr auto storage =
      qops::operation_storage<active_operation>::value;

  template <class Queue, class Capture, class Receiver>
  queue_operation(Queue &queue, Capture &&capture,
                  Receiver &&receiver) noexcept(Static) {
    constexpr auto bytes = qops::add_storage({sizeof(State), alignof(State)},
                                             State::nested_storage);
    if (auto slot =
            bytes.alignment == 0 ? std::nullopt : queue.reserve(bytes.bytes)) {
      if constexpr (Static) {
        auto &backing = qops::get_static_storage(qex::get_env(receiver));
        active_.emplace(backing.template construct<State>(
            false, queue, std::move(*slot), std::forward<Capture>(capture),
            std::forward<Receiver>(receiver)));
      } else {
        active_.emplace(queue, std::move(*slot), std::forward<Capture>(capture),
                        std::forward<Receiver>(receiver));
      }
    } else {
      rejected_.emplace(std::forward<Receiver>(receiver));
    }
  }

  void start() & noexcept {
    if (active_) {
      qex::start(*active_);
    } else {
      auto receiver = std::move(queue_value(rejected_));
      qex::set_error(std::move(receiver), queue_resource_error::exhausted);
    }
  }

private:
  std::optional<active_operation> active_;
  std::optional<R> rejected_;
};

template <class T, bool Push> struct queue_sender {
  using sender_concept = qex::sender_t;
  bounded_queue<T> *queue;
  [[no_unique_address]] std::conditional_t<Push, T, queue_pushless> capture;

  template <queue_scheduler_env Env>
    requires(!qops::static_storage_env<Env> ||
             std::is_nothrow_move_constructible_v<T>)
  auto get_completion_signatures(Env &&) const noexcept
      -> queue_signatures<T, Push>;

  template <class R, class Env = qex::env_of_t<R>>
    requires queue_scheduler_env<Env> &&
             qex::receiver_of<R, queue_signatures<T, Push>> &&
             std::is_nothrow_move_constructible_v<std::remove_cvref_t<R>> &&
             (!qops::static_storage_env<Env> ||
              (std::is_nothrow_move_constructible_v<T> &&
               std::is_nothrow_constructible_v<std::remove_cvref_t<R>, R>))
  auto connect(R &&receiver) && noexcept(qops::static_storage_env<Env>) {
    using Receiver = std::remove_cvref_t<R>;
    using State = queue_operation_state<T, Receiver, Push>;
    return queue_operation<State, Receiver, qops::static_storage_env<Env>>(
        *queue, std::move(capture), std::forward<R>(receiver));
  }
};

} // namespace detail

namespace execution::detail {

template <class State, class R>
struct operation_storage<sched_flow::detail::queue_operation<State, R, true>> {
  static constexpr auto value =
      sched_flow::detail::queue_operation<State, R, true>::storage;
};

} // namespace execution::detail

template <class T>
  requires std::is_object_v<T> && std::same_as<T, std::remove_cv_t<T>> &&
           detail::queue_constructible<T, T>
auto bounded_queue<T>::async_pop() noexcept {
  return detail::queue_sender<T, false>{this, {}};
}

template <class T>
  requires std::is_object_v<T> && std::same_as<T, std::remove_cv_t<T>> &&
           detail::queue_constructible<T, T>
           template <class... Args>
             requires detail::queue_constructible<T, Args...>
auto bounded_queue<T>::async_emplace(Args &&...args) noexcept(
    std::is_nothrow_constructible_v<T, Args...>) {
  return detail::queue_sender<T, true>{this, T(std::forward<Args>(args)...)};
}

} // namespace sched_flow
