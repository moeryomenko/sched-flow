#include <sched-flow/hosted.hpp>
#include <sched-flow/static-connect.hpp>

#include <array>
#include <cstdlib>
#include <memory>
#include <optional>

#if defined(__cpp_exceptions) || defined(_CPPUNWIND)
#error "This installed consumer must compile without exceptions"
#endif

namespace erased_test {
extern bool fail_ordinary_allocation;
}

namespace {

namespace ex = sched_flow::execution;

void check(bool condition) {
  if (!condition) {
    std::abort();
  }
}

struct sink {
  using receiver_concept = ex::receiver_t;
  int *result;

  void set_value(int value) && noexcept { *result = value; }
  void set_stopped() && noexcept { *result = -1; }
};

struct alignas(128) move_probe {
  int *moves;
  int value;

  move_probe(int &count, int input) noexcept : moves(&count), value(input) {}
  move_probe(move_probe &&other) noexcept
      : moves(other.moves), value(other.value) {
    ++*moves;
  }
};

template <class S, class R>
concept statically_preparable =
    requires { ex::static_connection_requirements<S, R>(); };

struct throwing_function {
  decltype(ex::just(1)) operator()(int &) &&;
};

using invalid_let = decltype(ex::let_value(ex::just(1), throwing_function{}));
static_assert(!statically_preparable<invalid_let, sink>);

struct throwing_copy {
  throwing_copy(const throwing_copy &) noexcept(false);
};

struct read_borrow {
  throwing_copy &operator()() && noexcept { std::abort(); }
};

struct copy_sink {
  using receiver_concept = ex::receiver_t;
  void set_value(throwing_copy &&) && noexcept;
};

using invalid_transfer = decltype(ex::schedule_from(
    ex::inline_scheduler{}, ex::then(ex::just(), read_borrow{})));
static_assert(!statically_preparable<invalid_transfer, copy_sink>);

void prepare_and_transfer() {
  ex::manual_execution_context target;

  int moves = 0;
  auto work = ex::just(move_probe{moves, 7}) |
              ex::let_value([](move_probe &probe) noexcept {
                return ex::just(probe.value + 1);
              }) |
              ex::continues_on(target.get_scheduler());

  using Work = decltype(work);

  constexpr auto needs = *ex::static_connection_requirements<Work, sink>();

  static_assert(needs.alignment >= alignof(move_probe));

  alignas(needs.alignment) std::array<std::byte, needs.bytes + 1> backing{};
  ex::static_operation_storage short_storage{
      std::span(backing).first(needs.bytes - 1)};
  ex::static_operation_storage misaligned_storage{
      std::span(backing).subspan(1)};

  int result = 0;

  const int initial_moves = moves;

  const auto try_bind = [&](ex::static_operation_storage &storage) noexcept {
    return ex::try_prepare_static_connection(storage, std::move(work),
                                             sink{&result});
  };
  auto short_result = try_bind(short_storage);
  check(!short_result &&
        short_result.error() == ex::static_storage_error::short_backing);

  auto misaligned_result = try_bind(misaligned_storage);
  check(!misaligned_result && misaligned_result.error() ==
                                  ex::static_storage_error::misaligned_backing);

  check(result == 0 && moves == initial_moves);

  check(short_storage.idle() && misaligned_storage.idle());

  check(!target.run_one());

  ex::static_operation_storage storage{std::span(backing).first(needs.bytes)};
  auto prepared = try_bind(storage);
  check(prepared.has_value() && !storage.idle());
  auto busy_result =
      ex::try_prepare_static_connection(storage, ex::just(5), sink{&result});
  check(!busy_result && busy_result.error() == ex::static_storage_error::busy);

  ex::start(*prepared);

  check(result == 0 && target.run_one() && result == 8);

  prepared->reset();

  check(storage.idle());
  auto abandoned =
      ex::try_prepare_static_connection(storage, ex::just(9), sink{&result});
  check(abandoned.has_value());
  abandoned->reset();

  check(storage.idle() && result == 8);
}

void reject_overlapping_backing() {
  using Work = decltype(ex::just(7));

  constexpr auto needs = *ex::static_connection_requirements<Work, sink>();

  alignas(needs.alignment) alignas(ex::static_operation_storage)
      std::array<std::byte, needs.bytes + sizeof(ex::static_operation_storage)>
          backing{};
  auto *descriptor = std::construct_at(
      reinterpret_cast<ex::static_operation_storage *>(backing.data()),
      std::span(backing));

  int result = 0;
  auto rejected = ex::try_prepare_static_connection(*descriptor, ex::just(7),
                                                    sink{&result});
  check(!rejected &&
        rejected.error() == ex::static_storage_error::overlaps_storage);

  check(result == 0 && descriptor->idle());
  std::destroy_at(descriptor);
}

struct borrow_receiver {
  using receiver_concept = ex::receiver_t;
  std::optional<ex::static_operation> *operation;
  ex::static_operation_storage *backing;
  int *result;

  void set_value(const int &value) && noexcept {
    auto *storage = backing;

    auto *output = result;
    operation->reset();

    check(!storage->idle());

    *output = value;
  }

  void set_stopped() && noexcept { std::abort(); }
};

template <class Child>
void destroy_facade(Child child, ex::manual_execution_context *context) {
  auto work = ex::let_value(ex::just(37), [child = std::move(child)](
                                              int &value) mutable noexcept {
    return ex::then(std::move(child),
                    [borrow = &value]() noexcept -> int & { return *borrow; });
  });

  using Work = decltype(work);

  constexpr auto needs =
      *ex::static_connection_requirements<Work, borrow_receiver>();
  alignas(needs.alignment) std::array<std::byte, needs.bytes> backing{};
  ex::static_operation_storage storage(backing);
  std::optional<ex::static_operation> operation;

  int result = 0;
  auto prepared = ex::try_prepare_static_connection(
      storage, std::move(work), borrow_receiver{&operation, &storage, &result});
  check(prepared.has_value());

  operation.emplace(std::move(*prepared));

  ex::start(*operation);
  if (context) {
    check(operation.has_value() && !storage.idle() && result == 0);

    check(context->run_one());
  }

  check(!operation.has_value() && storage.idle() && result == 37);
}

template <class Scheduler> struct scoped_sink : sink {
  Scheduler origin;

  struct environment {
    Scheduler origin;
    Scheduler query(ex::get_scheduler_t) const noexcept { return origin; }
  };

  environment get_env() const noexcept { return {origin}; }
};

void scoped_composition() {
  ex::manual_execution_context origin;

  ex::manual_execution_context target;

  auto from = origin.get_scheduler();

  auto to = target.get_scheduler();
  auto scoped = ex::on(to, ex::let_stopped(ex::just_stopped(), []() noexcept {
                         return ex::just_error(29);
                       }));
  auto work = std::move(scoped) |
              ex::on(to, ex::let_error([](int &value) noexcept {
                       return ex::just(value + 1);
                     })) |
              ex::then([](int value) noexcept { return value * 2; });

  using Receiver = scoped_sink<decltype(from)>;

  constexpr auto needs =
      *ex::static_connection_requirements<decltype(work), Receiver>();

  alignas(needs.alignment) std::array<std::byte, needs.bytes> backing{};
  ex::static_operation_storage storage(backing);

  int result = 0;
  auto prepared = ex::try_prepare_static_connection(storage, std::move(work),
                                                    Receiver{{&result}, from});
  check(prepared.has_value());
  ex::start(*prepared);

  check(result == 0 && target.run_one() && result == 0);
  check(origin.run_one() && result == 0);
  check(target.run_one() && result == 0);
  check(origin.run_one() && result == 60);

  prepared->reset();

  check(storage.idle());
}

} // namespace

int main() {
  erased_test::fail_ordinary_allocation = true;

  prepare_and_transfer();

  reject_overlapping_backing();

  destroy_facade(ex::just(), nullptr);

  ex::manual_execution_context target;
  destroy_facade(ex::schedule(target.get_scheduler()), &target);

  scoped_composition();
}
