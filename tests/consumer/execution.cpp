#include <sched-flow/execution.hpp>

#include <cstddef>
#include <new>
#include <type_traits>

#if defined(TEST_WITHOUT_EXCEPTIONS) &&                                        \
    (defined(__cpp_exceptions) || defined(_CPPUNWIND))
#error "This installed execution consumer must compile without exceptions"
#endif

namespace {

namespace ex = sched_flow::execution;

struct state;

struct receiver {
  using receiver_concept = ex::receiver_t;
  int *result;
  state **owner;

  void set_value(int value) && noexcept;
};

struct alignas(64) state {
  using operation_state_concept = ex::operation_state_t;

  explicit state(receiver target) noexcept : target(target) {}
  state(state &&) = delete;

  void start() & noexcept {
    ex::set_value(static_cast<receiver &&>(target), 42);
  }

  receiver target;
};

void receiver::set_value(int value) && noexcept {
  int *output = result;

  state *operation = *owner;
  *owner = nullptr;

  operation->~state();

  *output = value;
}

struct sender {
  using sender_concept = ex::sender_t;
  using completion_signatures = ex::completion_signatures<ex::set_value_t(int)>;

  state connect(receiver target) const & noexcept { return state(target); }
};

struct unmarked_member_signatures {
  auto get_completion_signatures(ex::empty_env) const noexcept
      -> ex::completion_signatures<ex::set_stopped_t()>;
};

struct unmarked_nested_signatures {
  using completion_signatures = ex::completion_signatures<ex::set_stopped_t()>;
};

static_assert(!std::invocable<ex::get_completion_signatures_t,
                              unmarked_member_signatures, ex::empty_env>);
static_assert(!std::invocable<ex::get_completion_signatures_t,
                              unmarked_nested_signatures, ex::empty_env>);
static_assert(ex::sender_to<const sender &, receiver &>);
static_assert(std::same_as<ex::completion_signatures_of_t<const sender &>,
                           sender::completion_signatures>);
static_assert(
    !std::is_move_constructible_v<ex::connect_result_t<sender, receiver>>);

struct immovable_payload {
  int value;

  explicit constexpr immovable_payload(int value) noexcept : value(value) {}
  immovable_payload(immovable_payload &&) = delete;
};

struct movable_payload {
  int value;
  int moves = 0;

  explicit constexpr movable_payload(int value) noexcept : value(value) {}
  constexpr movable_payload(movable_payload &&other) noexcept
      : value(other.value), moves(other.moves + 1) {}
};

struct throwing_move_payload {
  int value;

  explicit throwing_move_payload(int value) noexcept : value(value) {}
  throwing_move_payload(throwing_move_payload &&) noexcept(false);
};

template <class Argument> struct completion_receiver {
  using receiver_concept = ex::receiver_t;

  constexpr int set_value(Argument input) && noexcept { return input.value; }
  constexpr int set_error(Argument input) && noexcept { return input.value; }
};

template <class Tag, class Receiver, class Payload>
concept accepts_prvalue = requires { Tag{}(Receiver{}, Payload{0}); };

using immovable_by_value = completion_receiver<immovable_payload>;
static_assert(immovable_by_value{}.set_value(immovable_payload{11}) == 11);
static_assert(immovable_by_value{}.set_error(immovable_payload{12}) == 12);
static_assert(
    !accepts_prvalue<ex::set_value_t, immovable_by_value, immovable_payload>);
static_assert(
    !accepts_prvalue<ex::set_error_t, immovable_by_value, immovable_payload>);

using immovable_by_reference = completion_receiver<immovable_payload &&>;
static_assert(ex::set_value(immovable_by_reference{}, immovable_payload{13}) ==
              13);
static_assert(ex::set_error(immovable_by_reference{}, immovable_payload{14}) ==
              14);

struct move_observer {
  using receiver_concept = ex::receiver_t;

  constexpr int set_value(movable_payload input) && noexcept {
    return input.moves == 1 ? input.value : -1;
  }
  constexpr int set_error(movable_payload input) && noexcept {
    return input.moves == 1 ? input.value : -1;
  }
};

static_assert(ex::set_value(move_observer{}, movable_payload{15}) == 15);
static_assert(ex::set_error(move_observer{}, movable_payload{16}) == 16);
static_assert(!accepts_prvalue<ex::set_value_t,
                               completion_receiver<throwing_move_payload>,
                               throwing_move_payload>);
static_assert(!accepts_prvalue<ex::set_error_t,
                               completion_receiver<throwing_move_payload>,
                               throwing_move_payload>);

struct typed_error {
  int code;
};

struct reference_observer {
  using receiver_concept = ex::receiver_t;

  constexpr int &set_value(int &input) && noexcept { return input; }
  constexpr const typed_error *set_error(const typed_error &input) && noexcept {
    return &input;
  }
};

constexpr bool lvalue_identity() {
  int value = 17;

  const typed_error error{18};

  return &ex::set_value(reference_observer{}, value) == &value &&
         ex::set_error(reference_observer{}, error) == &error;
}

static_assert(lvalue_identity());
static_assert(
    std::same_as<decltype(ex::set_error(reference_observer{}, typed_error{18})),
                 const typed_error *>);
static_assert(ex::receiver_of<
              reference_observer,
              ex::completion_signatures<ex::set_value_t(int &),
                                        ex::set_error_t(const typed_error &)>>);

} // namespace

int main() {
  int result = 0;

  state *owner = nullptr;
  receiver target{&result, &owner};

  const sender source;

  alignas(state) std::byte storage[sizeof(state)];

  owner =
      ::new (static_cast<void *>(storage)) state(ex::connect(source, target));

  const bool deferred = result == 0;

  ex::start(*owner);

  return deferred && owner == nullptr && result == 42 ? 0 : 1;
}
