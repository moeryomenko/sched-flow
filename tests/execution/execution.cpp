#include <sched-flow/execution.hpp>

#include <cstdlib>
#include <memory>
#include <type_traits>
#include <utility>

namespace {

namespace ex = sched_flow::execution;
namespace sf = sched_flow;

struct value_tag : ex::receiver_t {};
struct typed_error {
  int code;
};

struct environment {
  constexpr sf::never_stop_token query(sf::get_stop_token_t) const noexcept {
    return {};
  }
};

struct destination {
  using receiver_concept = value_tag;
  const environment &get_env() const & noexcept { return env; }
  void set_value(int &value) && noexcept { ++value; }
  int set_error(typed_error error) && noexcept { return error.code; }
  void set_stopped() && noexcept {}

  environment env;
};

struct final_receiver final : destination {};
struct move_only_receiver : destination {
  move_only_receiver() = default;
  move_only_receiver(move_only_receiver &&) = default;
};
struct unmarked_receiver {
  void set_stopped() && noexcept {}
};
struct throwing_receiver {
  using receiver_concept = ex::receiver_t;
  void set_value(int &) && noexcept {}
  void set_error(typed_error) && noexcept {}
  void set_stopped() &&;
};
struct throwing_environment_receiver {
  using receiver_concept = ex::receiver_t;
  environment get_env() const;
};
struct tag_only_receiver {
  using receiver_concept = ex::receiver_t;
  [[maybe_unused]] friend void tag_invoke(ex::set_stopped_t,
                                          tag_only_receiver &&) noexcept {}
};

using completions = ex::completion_signatures<
    ex::set_value_t(int &), ex::set_error_t(typed_error), ex::set_stopped_t()>;
static_assert(ex::receiver_of<destination &, completions>);
static_assert(ex::receiver_of<const destination &, completions>);
static_assert(ex::receiver<move_only_receiver>);
static_assert(!ex::receiver<move_only_receiver &>);
static_assert(!ex::receiver<final_receiver>);
static_assert(!ex::receiver<unmarked_receiver>);
static_assert(!ex::receiver<throwing_environment_receiver>);
static_assert(!ex::receiver_of<destination, int>);
static_assert(!ex::receiver_of<
              destination, ex::completion_signatures<ex::set_value_t(int)>>);
static_assert(!ex::receiver_of<throwing_receiver, completions>);
static_assert(!std::invocable<ex::set_value_t, destination &, int &>);
static_assert(!std::invocable<ex::set_error_t, const destination, typed_error>);
static_assert(!std::invocable<ex::set_stopped_t, throwing_receiver>);
static_assert(!std::invocable<ex::set_stopped_t, tag_only_receiver>);
static_assert(std::invocable<ex::set_stopped_t, unmarked_receiver>);
static_assert(std::same_as<ex::env_of_t<destination>, const environment &>);
static_assert(std::same_as<ex::env_of_t<int>, ex::empty_env>);
static_assert(std::same_as<sf::stop_token_of_t<ex::env_of_t<destination>>,
                           sf::never_stop_token>);

template <class Signature>
concept valid_signature =
    requires { typename ex::completion_signatures<Signature>; };

static_assert(!valid_signature<ex::set_value_t(int) noexcept>);
static_assert(!valid_signature<ex::set_error_t()>);
static_assert(!valid_signature<ex::set_error_t(int, int)>);
static_assert(!valid_signature<ex::set_stopped_t(int)>);

struct immovable_state {
  using operation_state_concept = ex::operation_state_t;

  immovable_state() = default;
  immovable_state(immovable_state &&) = delete;
  int start() & noexcept { return 7; }
};

struct throwing_state {
  using operation_state_concept = ex::operation_state_t;
  void start() &;
};

static_assert(ex::operation_state<immovable_state>);
static_assert(!ex::operation_state<immovable_state &>);
static_assert(!ex::operation_state<throwing_state>);
static_assert(!std::invocable<ex::start_t, immovable_state>);

struct leaf {
  using sender_concept = ex::sender_t;
  using completion_signatures = completions;

  int *queries;

  auto get_completion_signatures(const environment &) & noexcept
      -> ex::completion_signatures<ex::set_error_t(typed_error)> {
    ++*queries;
    return {};
  }
  auto get_completion_signatures(const environment &) const & noexcept
      -> ex::completion_signatures<ex::set_stopped_t()> {
    ++*queries;
    return {};
  }
  auto get_completion_signatures(const environment &) && noexcept
      -> ex::completion_signatures<ex::set_value_t(int &)> {
    ++*queries;
    return {};
  }
  auto get_completion_signatures(
      environment &&) && -> ex::completion_signatures<ex::set_value_t(int),
                                                      ex::set_stopped_t()> {
    ++*queries;
    return {};
  }

  immovable_state connect(destination) & noexcept { return {}; }
  immovable_state connect(destination) const & { return {}; }
  immovable_state connect(destination) && noexcept { return {}; }
};

struct opaque_untyped {
  using sender_concept = ex::sender_t;
  immovable_state connect(destination) const noexcept { return {}; }
};

struct noexcept_but_bad_connection {
  using sender_concept = ex::sender_t;
  int connect(destination) const noexcept { return 0; }
};

struct bad_signature_sender {
  using sender_concept = ex::sender_t;
  using completion_signatures = completions;
  int get_completion_signatures(ex::empty_env) const noexcept { return 0; }
};

struct awaitable_only {
  bool await_ready() const noexcept { return true; }
  template <class Handle> void await_suspend(Handle) const noexcept {}
  void await_resume() const noexcept {}
};

static_assert(ex::sender_to<leaf &, destination &>);
static_assert(ex::sender_to<const leaf &, destination>);
static_assert(ex::sender_to<leaf, destination>);
static_assert(!ex::sender_to<leaf, final_receiver>);
static_assert(
    std::same_as<ex::completion_signatures_of_t<leaf &, const environment &>,
                 ex::completion_signatures<ex::set_error_t(typed_error)>>);
static_assert(std::same_as<
              ex::completion_signatures_of_t<const leaf &, const environment &>,
              ex::completion_signatures<ex::set_stopped_t()>>);
static_assert(
    std::same_as<ex::completion_signatures_of_t<leaf, const environment &>,
                 ex::completion_signatures<ex::set_value_t(int &)>>);
static_assert(std::same_as<ex::completion_signatures_of_t<leaf>, completions>);
static_assert(std::same_as<ex::completion_signatures_of_t<leaf, environment>,
                           ex::completion_signatures<ex::set_value_t(int),
                                                     ex::set_stopped_t()>>);
static_assert(noexcept(ex::get_completion_signatures(leaf{}, environment{})));
static_assert(
    std::same_as<ex::connect_result_t<leaf &, destination &>, immovable_state>);
static_assert(noexcept(ex::connect(std::declval<leaf &>(), destination{})));
static_assert(!noexcept(ex::connect(std::declval<const leaf &>(),
                                    destination{})));
static_assert(ex::sender<opaque_untyped> && !ex::sender_in<opaque_untyped>);
static_assert(std::invocable<ex::connect_t, opaque_untyped, destination &>);
static_assert(
    !std::invocable<ex::connect_t, noexcept_but_bad_connection, destination>);
static_assert(!ex::sender_in<bad_signature_sender>);
static_assert(!ex::sender<awaitable_only>);

struct inline_scheduler {
  using scheduler_concept = ex::scheduler_t;
  bool operator==(const inline_scheduler &) const noexcept = default;

  struct attributes;
  struct scheduled_sender;
  constexpr scheduled_sender schedule() const & noexcept;
};

struct inline_scheduler::attributes {
  constexpr inline_scheduler
  query(const ex::get_completion_scheduler_t<ex::set_value_t> &tag)
      const & noexcept {
    // Verify that the canonical object is used even when the caller copies it.
    if (&tag != &ex::get_completion_scheduler<ex::set_value_t>) {
      std::abort();
    }

    return {};
  }
};

struct inline_scheduler::scheduled_sender {
  using sender_concept = ex::sender_t;
  using completion_signatures = ex::completion_signatures<ex::set_value_t()>;
  constexpr attributes get_env() const noexcept { return {}; }
};

constexpr inline_scheduler::scheduled_sender
inline_scheduler::schedule() const & noexcept {
  return {};
}

struct missing_scheduler {
  using scheduler_concept = ex::scheduler_t;
  bool operator==(const missing_scheduler &) const noexcept = default;
  opaque_untyped schedule() const noexcept { return {}; }
};

static_assert(ex::scheduler<inline_scheduler>);
static_assert(ex::scheduler<const inline_scheduler &>);
static_assert(!ex::scheduler<missing_scheduler>);
static_assert(noexcept(ex::schedule(inline_scheduler{})));
static_assert(std::same_as<ex::schedule_result_t<inline_scheduler>,
                           inline_scheduler::scheduled_sender>);
constexpr auto value_scheduler = ex::get_completion_scheduler<ex::set_value_t>;
static_assert(value_scheduler(ex::get_env(ex::schedule(inline_scheduler{}))) ==
              inline_scheduler{});
static_assert(sf::forwarding_query(value_scheduler));
static_assert(
    sf::forwarding_query(ex::get_completion_scheduler<ex::set_error_t>));
static_assert(
    sf::forwarding_query(ex::get_completion_scheduler<ex::set_stopped_t>));
static_assert(!std::invocable<decltype(value_scheduler), ex::empty_env>);
static_assert(!std::invocable<ex::get_completion_scheduler_t<ex::set_error_t>,
                              inline_scheduler::attributes>);

enum class channel : unsigned char { value, error, stopped };

template <channel Channel> struct delivery_state;

template <channel Channel> struct destroying_receiver {
  using receiver_concept = ex::receiver_t;
  std::unique_ptr<delivery_state<Channel>> *owner;
  int *result;

  void complete(int value) && noexcept {
    // Capture only independent data before destroying this receiver's state.
    int *out = result;
    owner->reset();
    *out = value;
  }

  void set_value(int value) && noexcept { std::move(*this).complete(value); }
  void set_error(typed_error error) && noexcept {
    std::move(*this).complete(error.code);
  }
  void set_stopped() && noexcept { std::move(*this).complete(3); }
};

template <channel Channel> struct alignas(64) delivery_state {
  using operation_state_concept = ex::operation_state_t;

  explicit delivery_state(destroying_receiver<Channel> target) noexcept
      : target(target) {}
  delivery_state(delivery_state &&) = delete;

  void start() & noexcept {
    if constexpr (Channel == channel::value) {
      ex::set_value(std::move(target), 1);
    } else if constexpr (Channel == channel::error) {
      ex::set_error(std::move(target), typed_error{2});
    } else {
      ex::set_stopped(std::move(target));
    }
  }

  destroying_receiver<Channel> target;
};

template <channel Channel> struct delivery_sender {
  using sender_concept = ex::sender_t;

  delivery_state<Channel>
  connect(destroying_receiver<Channel> target) && noexcept {
    return delivery_state<Channel>(target);
  }
};

template <channel Channel> bool completes_and_destroys(int expected) {
  using state = delivery_state<Channel>;

  std::unique_ptr<state> owner;

  int result = 0;
  // Direct initialization elides the immovable connect result; reset frees
  // the storage so a post-completion state access is visible to ASan.
  owner.reset(
      new state(ex::connect(delivery_sender<Channel>{},
                            destroying_receiver<Channel>{&owner, &result})));
  ex::start(*owner);

  return owner == nullptr && result == expected;
}

} // namespace

int main() {
  int queries = 0;
  leaf sender{&queries};

  destination receiver{};
  static_cast<void>(
      ex::get_completion_signatures(sender, ex::get_env(receiver)));
  auto state = ex::connect(sender, receiver);

  int value = 0;
  ex::set_value(static_cast<destination &&>(receiver), value);

  return queries == 0 && value == 1 && ex::start(state) == 7 &&
                 ex::set_error(destination{}, typed_error{9}) == 9 &&
                 completes_and_destroys<channel::value>(1) &&
                 completes_and_destroys<channel::error>(2) &&
                 completes_and_destroys<channel::stopped>(3)
             ? 0
             : 1;
}
