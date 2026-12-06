#include <sched-flow/ext/erased.hpp>
#include <sched-flow/hosted.hpp>

#include <array>
#include <cstddef>
#include <cstdlib>
#include <limits>
#include <new>
#include <optional>
#include <span>
#include <type_traits>
#include <utility>

namespace ex = sched_flow::execution;
namespace ext = sched_flow::ext;

namespace erased_test {
extern bool fail_ordinary_allocation;
}

namespace {
using erased_test::fail_ordinary_allocation;

void check(bool condition) {
  if (!condition)
    std::abort();
}

struct offset_query {};
struct omitted_query {};
struct convertible_query : offset_query {};

struct environment {
  int offset;

  int query(const offset_query &) const noexcept { return offset; }
  int query(const omitted_query &) const noexcept { return 100; }
};

struct receiver {
  using receiver_concept = ex::receiver_t;

  int *result;
  std::optional<ext::erased_operation> *owner = nullptr;

  environment get_env() const noexcept { return {7}; }
  void set_value(int value) && noexcept {
    *result = value;

    if (owner)
      owner->reset();
  }
};

struct schedule_receiver {
  using receiver_concept = ex::receiver_t;
  bool *done;
  void set_value() && noexcept { *done = true; }
};

using signatures = ex::completion_signatures<ex::set_value_t(int)>;
using queries = ext::erased_queries<int(offset_query)>;
using sender = ext::any_sender<signatures, queries>;
using erased_receiver = ext::any_receiver<signatures, queries>;

template <class Env, class Query>
concept has_query =
    requires(const Env &env, const Query &key) { env.query(key); };

static_assert(has_query<ex::env_of_t<erased_receiver>, offset_query>);
static_assert(!has_query<ex::env_of_t<erased_receiver>, omitted_query>);
static_assert(!has_query<ex::env_of_t<erased_receiver>, convertible_query>);
static_assert(!has_query<ex::env_of_t<sender>, offset_query>);

struct throwing_environment {
  int query(const offset_query &) const { return 0; }
};
struct wrong_result_environment {
  short query(const offset_query &) const noexcept { return 0; }
};
template <class Env> struct receiver_with_environment {
  using receiver_concept = ex::receiver_t;

  Env get_env() const noexcept { return {}; }
  void set_value(int) && noexcept {}
};
static_assert(
    !std::is_constructible_v<
        erased_receiver, receiver_with_environment<throwing_environment> &>);
static_assert(!std::is_constructible_v<
              erased_receiver,
              receiver_with_environment<wrong_result_environment> &>);
static_assert(!std::is_constructible_v<erased_receiver, receiver &&>);

struct lvalue_query_environment {
  int query(const offset_query &) const & noexcept { return 12; }
  int query(const offset_query &) const && = delete;
};
static_assert(std::is_constructible_v<
              erased_receiver,
              receiver_with_environment<lvalue_query_environment> &>);

struct reference_environment {
  int value = 5;
  const int &query(const offset_query &) const noexcept { return value; }
};
using reference_receiver =
    ext::any_receiver<signatures,
                      ext::erased_queries<const int &(offset_query)>>;
static_assert(!std::is_constructible_v<
              reference_receiver,
              receiver_with_environment<reference_environment> &>);

template <class... Entries>
concept valid_queries = requires { typename ext::erased_queries<Entries...>; };
static_assert(!valid_queries<int(sched_flow::get_stop_token_t)>);
static_assert(!valid_queries<int(ex::get_scheduler_t)>);
static_assert(!valid_queries<int(sched_flow::get_allocator_t)>);
static_assert(!valid_queries<int(offset_query), short(offset_query)>);

constexpr auto last_byte = std::numeric_limits<std::size_t>::max();
using ext::erased_detail::layout_for;
static_assert(layout_for({{last_byte, 1}, {1, 2}}).error() ==
              ext::erased_storage_error::size_overflow);
static_assert(layout_for({{last_byte - 1, 1}, {2, 2}}).error() ==
              ext::erased_storage_error::size_overflow);

template <bool NothrowConnect = true, class Signatures = signatures>
struct source_model {
  using sender_concept = ex::sender_t;
  using completion_signatures = Signatures;
  int *destructions;

  struct alignas(128) state {
    using operation_state_concept = ex::operation_state_t;
    erased_receiver target;
    int *destructions;
    const state *address = this;

    state(erased_receiver output, int *counter) noexcept
        : target(output), destructions(counter) {}
    state(state &&) = delete;
    ~state() { ++*destructions; }

    void start() noexcept {
      check(address == this);
      ex::set_value(std::move(target), target.get_env().query(offset_query{}));
    }
  };

  state connect(erased_receiver target) && noexcept(NothrowConnect) {
    return state(target, destructions);
  }
};

using source = source_model<>;
using wrong_signatures =
    source_model<true, ex::completion_signatures<ex::set_value_t(long)>>;
using throwing_connect = source_model<false>;
struct alignas(128) over_aligned_source : source {};
struct large_source : source {
  std::array<std::byte, sender::inline_capacity> extra;
};
static_assert(std::is_constructible_v<sender, source>);
static_assert(!std::is_constructible_v<sender, wrong_signatures>);
static_assert(!std::is_constructible_v<sender, throwing_connect>);
static_assert(!std::is_constructible_v<sender, over_aligned_source>);
static_assert(!std::is_constructible_v<sender, large_source>);

void check_storage_and_lifetime() {
  int destructions = 0;

  int result = 0;

  alignas(128) std::array<std::byte, 512> bytes{};

  sender work{source{&destructions}};
  const auto layout = work.requirements<receiver>();
  check(layout && layout->alignment == 128);
  const auto storage = std::span{bytes}.first(layout->bytes);

  fail_ordinary_allocation = true;

  check(
      work.connect_checked(storage.first(storage.size() - 1), receiver{&result})
          .error() == ext::erased_storage_error::short_backing);
  check(work.connect_checked(std::span{bytes}.subspan(1), receiver{&result})
            .error() == ext::erased_storage_error::misaligned_backing);
  check(!result && !destructions);

  std::optional<ext::erased_operation> owner;
  auto connection = work.connect_checked(storage, receiver{&result, &owner});
  check(connection.has_value());
  owner.emplace(std::move(*connection));
  ex::start(*owner);
  check(!owner && result == 7 && destructions == 1);

  check(work.requirements<receiver>().error() ==
        ext::erased_storage_error::empty_sender);

  sender unused{source{&destructions}};
  {
    auto unstarted = unused.connect_checked(storage, receiver{&result});
    check(unstarted.has_value());
  }

  check(destructions == 2);

  fail_ordinary_allocation = false;
}

struct payload {
  payload() = default;
  payload(payload &&) = delete;
};

struct stopped_error_receiver {
  using receiver_concept = ex::receiver_t;
  sched_flow::inplace_stop_token token;
  int *result;

  struct env {
    sched_flow::inplace_stop_token token;
    sched_flow::inplace_stop_token
    query(sched_flow::get_stop_token_t) const noexcept {
      return token;
    }
  };
  env get_env() const noexcept { return {token}; }
  void set_error(payload &&) && noexcept { *result = 1; }
  void set_stopped() && noexcept { *result = 2; }
  void set_value() && noexcept { *result = 3; }
};

void check_stop_query_and_completions() {
  using view = ext::any_receiver<
      ex::completion_signatures<ex::set_error_t(payload), ex::set_stopped_t()>,
      ext::erased_queries<sched_flow::inplace_stop_token(
          sched_flow::get_stop_token_t)>>;

  static_assert(
      ex::receiver_of<view, ex::completion_signatures<ex::set_error_t(payload),
                                                      ex::set_stopped_t()>>);

  sched_flow::inplace_stop_source source;

  int result = 0;
  stopped_error_receiver target{source.get_token(), &result};
  view error{target};
  check(!sched_flow::get_stop_token(ex::get_env(error)).stop_requested());
  ex::set_error(std::move(error), payload{});

  check(result == 1);

  view stopped{target};

  source.request_stop();

  check(sched_flow::get_stop_token(ex::get_env(stopped)).stop_requested());
  ex::set_stopped(std::move(stopped));

  check(result == 2);
}

void check_scheduler() {
  ex::inline_scheduler concrete;

  using scheduler =
      ext::any_scheduler<ex::completion_signatures<ex::set_value_t()>>;

  static_assert(ex::scheduler<scheduler>);

  static_assert(!std::is_constructible_v<scheduler, ex::inline_scheduler &&>);

  scheduler erased{concrete};

  ex::inline_scheduler other;
  check(erased == scheduler{other});
  check(ex::get_forward_progress_guarantee(erased) ==
        ex::get_forward_progress_guarantee(concrete));
  auto work = ex::schedule(erased);
  check(ex::get_completion_scheduler<ex::set_value_t>(ex::get_env(work)) ==
        erased);

  bool done = false;

  alignas(128) std::array<std::byte, 512> bytes{};
  auto op = work.connect_checked(bytes, schedule_receiver{&done});
  check(op.has_value());
  ex::start(*op);

  check(done);
}

void check_deferred_scheduling() {
  using scheduler = ext::any_scheduler<
      ex::completion_signatures<ex::set_value_t(), ex::set_stopped_t()>,
      ext::erased_queries<sched_flow::inplace_stop_token(
          sched_flow::get_stop_token_t)>>;

  ex::manual_execution_context context;
  auto underlying = context.get_scheduler();
  scheduler erased{underlying};
  auto work = ex::schedule(erased);

  static_assert(!has_query<ex::env_of_t<decltype(work)>,
                           ex::get_completion_scheduler_t<ex::set_stopped_t>>);

  sched_flow::inplace_stop_source source;

  int result = 0;

  alignas(128) std::array<std::byte, 512> bytes{};
  auto pending = work.connect_checked(
      bytes, stopped_error_receiver{source.get_token(), &result});
  check(pending.has_value());
  ex::start(*pending);
  ext::erased_operation owner{std::move(*pending)};

  check(result == 0);

  source.request_stop();

  check(context.run_one() && result == 2 && !context.run_one());
}

#ifndef TEST_WITHOUT_EXCEPTIONS
void check_hosted_connect() {
  ex::inline_scheduler concrete;
  ext::any_scheduler<> erased{concrete};
  auto work = ex::schedule(erased);

  static_assert(ex::sender_to<decltype(work), schedule_receiver>);

  bool done = false;
  auto connect = [&] {
    return ex::connect(std::move(work), schedule_receiver{&done});
  };

  fail_ordinary_allocation = true;

  bool exhausted = false;
  try {
    (void)connect();
  } catch (const std::bad_alloc &) {
    exhausted = true;
  }

  fail_ordinary_allocation = false;

  check(exhausted && !done);

  auto op = connect();
  ex::start(op);

  check(done);

  int destructions = 0;

  int result = 0;
  {
    auto aligned =
        ex::connect(sender{source{&destructions}}, receiver{&result});
    ex::start(aligned);

    check(result == 7);
  }

  check(destructions == 1);
}
#else
static_assert(!ex::sender_to<sender, receiver>);
#endif

} // namespace

int main() {
  check_storage_and_lifetime();

  check_stop_query_and_completions();

  check_scheduler();

  check_deferred_scheduling();
#ifndef TEST_WITHOUT_EXCEPTIONS
  check_hosted_connect();
#endif
}
