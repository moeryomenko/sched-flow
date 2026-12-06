#pragma once

#include <atomic>
#include <concepts>
#include <mutex>
#include <optional>
#include <thread>
#include <type_traits>
#include <utility>

namespace sched_flow {

namespace detail {

template <template <class> class> struct stop_callback_alias;

struct stop_registration {
  void (*invoke)(stop_registration &) noexcept;
  stop_registration *next = nullptr;
  stop_registration **previous_link = nullptr;
};

} // namespace detail

template <class Token>
concept stoppable_token =
    requires(const Token token) {
      typename detail::stop_callback_alias<Token::template callback_type>;
      { token.stop_requested() } noexcept -> std::same_as<bool>;
      { token.stop_possible() } noexcept -> std::same_as<bool>;
      { Token(token) } noexcept;
    } && std::copyable<Token> && std::equality_comparable<Token> &&
    std::swappable<Token>;

template <class Token>
concept unstoppable_token =
    stoppable_token<Token> && requires(const Token token) {
      requires std::bool_constant<!token.stop_possible()>::value;
    };

template <class Token, class CallbackFn>
using stop_callback_for_t = Token::template callback_type<CallbackFn>;

class never_stop_token {
  struct ignored_callback {
    explicit ignored_callback(never_stop_token, auto &&) noexcept {}
  };

public:
  template <class> using callback_type = ignored_callback;

  static constexpr bool stop_requested() noexcept { return false; }
  static constexpr bool stop_possible() noexcept { return false; }
  bool operator==(const never_stop_token &) const = default;
};

struct forwarding_query_t {
  template <class Query>
  constexpr auto operator()(const Query &query) const noexcept;
};

inline constexpr forwarding_query_t forwarding_query{};

template <class Query>
constexpr auto
forwarding_query_t::operator()(const Query &query) const noexcept {
  if constexpr (requires { query.query(forwarding_query); }) {
    static_assert(noexcept(query.query(forwarding_query)),
                  "forwarding_query customization must be noexcept");

    static_assert(std::same_as<decltype(query.query(forwarding_query)), bool>,
                  "forwarding_query customization must return bool");

    return query.query(forwarding_query);
  } else {
    return std::derived_from<Query, forwarding_query_t>;
  }
}

struct get_stop_token_t {
  static constexpr bool query(const forwarding_query_t &) noexcept {
    return true;
  }

  template <class Env>
  constexpr decltype(auto) operator()(const Env &env) const noexcept;
};

inline constexpr get_stop_token_t get_stop_token{};

template <class Env>
constexpr decltype(auto)
get_stop_token_t::operator()(const Env &env) const noexcept {
  if constexpr (requires { env.query(get_stop_token); }) {
    static_assert(noexcept(env.query(get_stop_token)),
                  "get_stop_token query must be noexcept");

    static_assert(stoppable_token<decltype(env.query(get_stop_token))>,
                  "get_stop_token query must return a stoppable_token");

    return env.query(get_stop_token);
  } else {
    return never_stop_token{};
  }
}

template <class Env>
using stop_token_of_t =
    std::remove_cvref_t<decltype(get_stop_token(std::declval<Env>()))>;

class inplace_stop_source;
template <class CallbackFn> class inplace_stop_callback;

class inplace_stop_token {
public:
  template <class CallbackFn>
  using callback_type = inplace_stop_callback<CallbackFn>;

  inplace_stop_token() = default;
  bool operator==(const inplace_stop_token &) const = default;

  bool stop_requested() const noexcept;
  bool stop_possible() const noexcept { return source_ != nullptr; }
  void swap(inplace_stop_token &other) noexcept {
    std::swap(source_, other.source_);
  }

private:
  friend class inplace_stop_source;
  template <class> friend class inplace_stop_callback;

  explicit constexpr inplace_stop_token(
      const inplace_stop_source *source) noexcept
      : source_(source) {}

  const inplace_stop_source *source_ = nullptr;
};

class inplace_stop_source {
public:
  constexpr inplace_stop_source() noexcept = default;
  inplace_stop_source(const inplace_stop_source &) = delete;
  inplace_stop_source(inplace_stop_source &&) = delete;
  inplace_stop_source &operator=(const inplace_stop_source &) = delete;
  inplace_stop_source &operator=(inplace_stop_source &&) = delete;
  ~inplace_stop_source() = default;

  constexpr inplace_stop_token get_token() const noexcept {
    return inplace_stop_token(this);
  }
  static constexpr bool stop_possible() noexcept { return true; }
  bool stop_requested() const noexcept {
    return requested_.load(std::memory_order_acquire);
  }

  bool request_stop() noexcept {
    std::unique_lock lock(mutex_);

    if (requested_.exchange(true, std::memory_order_acq_rel)) {
      return false;
    }

    notifying_thread_ = std::this_thread::get_id();

    while (head_ != nullptr) {
      auto &registration = *head_;

      unlink(registration);
      // A waiter may see the next callback instead of the interim null. Both
      // transitions publish completion of any previous callback.
      running_.store(&registration, std::memory_order_release);

      lock.unlock();

      registration.invoke(registration);
      // The callback can destroy its own registration. Only touch the source
      // now.
      lock.lock();

      running_.store(nullptr, std::memory_order_release);
      running_.notify_all();
    }

    return true;
  }

private:
  template <class> friend class inplace_stop_callback;

  bool try_register(detail::stop_registration &registration) const noexcept {
    const std::lock_guard lock(mutex_);

    if (requested_.load(std::memory_order_relaxed)) {
      return false;
    }

    registration.next = head_;

    registration.previous_link = &head_;
    if (head_ != nullptr) {
      head_->previous_link = &registration.next;
    }

    head_ = &registration;

    return true;
  }

  void deregister(detail::stop_registration &registration) const noexcept {
    std::unique_lock lock(mutex_);

    if (registration.previous_link != nullptr) {
      unlink(registration);
      return;
    }

    if (running_.load(std::memory_order_relaxed) != &registration) {
      return;
    }
    if (notifying_thread_ == std::this_thread::get_id()) {
      running_.store(nullptr, std::memory_order_relaxed);
      return;
    }

    // The source stays alive while this destructor waits. No subsequent
    // callback can reuse this address: stop has already sealed callback
    // registration.
    lock.unlock();

    running_.wait(&registration, std::memory_order_acquire);
  }

  static void unlink(detail::stop_registration &registration) noexcept {
    *registration.previous_link = registration.next;

    if (registration.next != nullptr) {
      registration.next->previous_link = registration.previous_link;
    }

    registration.previous_link = nullptr;
  }

  std::atomic<bool> requested_{false};
  mutable std::mutex mutex_;
  mutable detail::stop_registration *head_ = nullptr;
  mutable std::atomic<detail::stop_registration *> running_{nullptr};
  std::optional<std::thread::id> notifying_thread_;
};

inline bool inplace_stop_token::stop_requested() const noexcept {
  return source_ != nullptr && source_->stop_requested();
}

template <class CallbackFn>
class inplace_stop_callback : private detail::stop_registration {
  static_assert(
      std::invocable<CallbackFn> && std::destructible<CallbackFn>,
      "inplace_stop_callback requires an invocable, destructible callback");

public:
  using callback_type = CallbackFn;

  template <class Initializer>
    requires std::constructible_from<CallbackFn, Initializer>
  explicit inplace_stop_callback(
      inplace_stop_token token,
      Initializer
          &&initializer) noexcept(std::is_nothrow_constructible_v<CallbackFn,
                                                                  Initializer>)
      : detail::stop_registration{invoke_callback}, source_(token.source_),
        callback_(std::forward<Initializer>(initializer)) {
    if (source_ != nullptr && !source_->try_register(*this)) {
      source_ = nullptr;
      invoke_callback(*this);
    }
  }

  inplace_stop_callback(const inplace_stop_callback &) = delete;
  inplace_stop_callback(inplace_stop_callback &&) = delete;
  inplace_stop_callback &operator=(const inplace_stop_callback &) = delete;
  inplace_stop_callback &operator=(inplace_stop_callback &&) = delete;

  ~inplace_stop_callback() {
    if (source_ != nullptr) {
      source_->deregister(*this);
    }
  }

private:
  static void
  invoke_callback(detail::stop_registration &registration) noexcept {
    auto &self = static_cast<inplace_stop_callback &>(registration);
    std::forward<CallbackFn>(self.callback_)();
  }

  const inplace_stop_source *source_;
  CallbackFn callback_;
};

template <class CallbackFn>
inplace_stop_callback(inplace_stop_token, CallbackFn)
    -> inplace_stop_callback<CallbackFn>;

} // namespace sched_flow
