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

static_assert(ex::sender_to<const sender &, receiver &>);
static_assert(
    !std::is_move_constructible_v<ex::connect_result_t<sender, receiver>>);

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
