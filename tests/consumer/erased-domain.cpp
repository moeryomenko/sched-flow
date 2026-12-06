#include <sched-flow/ext/erased.hpp>
#include <sched-flow/hosted.hpp>

#include <array>
#include <concepts>
#include <cstddef>
#include <cstdlib>
#include <new>
#include <span>
#include <utility>

namespace ex = sched_flow::execution;
namespace ext = sched_flow::ext;

namespace erased_test {
extern bool fail_ordinary_allocation;
}

namespace {

using signatures = ex::completion_signatures<ex::set_value_t()>;
using erased_sender = ext::any_sender<signatures>;
using scheduled_sender = ex::schedule_result_t<ext::any_scheduler<>>;

struct observations {
  int outer_transforms = 0;
  int receiver_moves = 0;
  int completions = 0;
};

struct default_environment {
  observations *effects;
};

template <bool Consume> struct outer_domain {
  template <class S, class Env>
    requires std::same_as<S, erased_sender> || std::same_as<S, scheduled_sender>
  decltype(auto) transform_sender(S &&work, const Env &env) const noexcept {
    ++env.effects->outer_transforms;
    if constexpr (Consume)
      return S(std::forward<S>(work));
    else
      return std::forward<S>(work);
  }
};

template <bool Consume> struct outer_environment {
  observations *effects;

  outer_domain<Consume> query(ex::get_domain_t) const noexcept { return {}; }
};

template <class Env> struct receiver {
  using receiver_concept = ex::receiver_t;

  observations *effects;

  explicit receiver(observations &observed) noexcept : effects(&observed) {}
  receiver(receiver &&other) noexcept
      : effects(std::exchange(other.effects, nullptr)) {
    if (effects)
      ++effects->receiver_moves;
  }

  Env get_env() const noexcept { return {effects}; }
  void set_value() && noexcept { ++effects->completions; }
};

void check(bool condition) {
  if (!condition)
    std::abort();
}

template <class Env, class S>
void check_hosted_failure(S work, int expected_transforms,
                          bool sender_consumed) {
  observations effects;
  receiver<Env> target{effects};
  auto connect = [&] {
    return ex::connect(std::move(work), std::move(target));
  };
  erased_test::fail_ordinary_allocation = true;

  bool exhausted = false;
  try {
    (void)connect();
  } catch (const std::bad_alloc &) {
    exhausted = true;
  }

  erased_test::fail_ordinary_allocation = false;

  check(exhausted && effects.completions == 0);
  check(effects.outer_transforms == expected_transforms);
  check(effects.receiver_moves == 0);
  const auto remaining = work.template requirements<receiver<Env>>();
  if (sender_consumed) {
    check(!remaining &&
          remaining.error() == ext::erased_storage_error::empty_sender);
  } else {
    check(remaining.has_value());
    auto op = connect();
    ex::start(op);
    check(effects.receiver_moves == 1 && effects.completions == 1);
    check(effects.outer_transforms == 2 * expected_transforms);
  }
}

template <class S> void check_checked_retry(S work) {
  observations effects;
  receiver<outer_environment<true>> target{effects};
  auto connect = [&](std::span<std::byte> backing) {
    return work.connect_checked(backing, std::move(target));
  };
  const auto result = connect({});
  check(!result && result.error() == ext::erased_storage_error::short_backing);
  check(effects.receiver_moves == 0 && effects.outer_transforms == 0);

  alignas(std::max_align_t) std::array<std::byte, 256> backing{};

  erased_test::fail_ordinary_allocation = true;
  auto connected = connect(backing);
  check(connected.has_value());
  ex::start(*connected);
  erased_test::fail_ordinary_allocation = false;

  check(effects.receiver_moves == 1 && effects.completions == 1 &&
        effects.outer_transforms == 0);
}

struct concrete_source {
  using sender_concept = ex::sender_t;
};

struct contracted_domain {
  template <class Env>
    requires requires(const Env &env) {
      { ex::get_domain(env) } -> std::same_as<contracted_domain>;
    }
  auto transform_sender(concrete_source, const Env &) const noexcept {
    return ex::schedule(ex::inline_scheduler{});
  }
};

struct contracted_environment {
  observations *effects;

  contracted_domain query(ex::get_domain_t) const noexcept { return {}; }
};

void check_contracted_model_domain() {
  using contracted_sender =
      ext::any_sender<signatures,
                      ext::erased_queries<contracted_domain(ex::get_domain_t)>>;

  observations effects;

  auto work = contracted_sender{concrete_source{}};

  alignas(std::max_align_t) std::array<std::byte, 256> backing{};

  erased_test::fail_ordinary_allocation = true;

  auto connected =
      work.connect_checked(backing, receiver<contracted_environment>{effects});
  check(connected.has_value());
  ex::start(*connected);

  erased_test::fail_ordinary_allocation = false;

  check(effects.completions == 1);
}

template <class MakeSender> void check_sender_forms(MakeSender make_sender) {
  check_hosted_failure<default_environment>(make_sender(), 0, false);
  check_hosted_failure<outer_environment<false>>(make_sender(), 1, false);
  check_hosted_failure<outer_environment<true>>(make_sender(), 1, true);
  check_checked_retry(make_sender());
}

} // namespace

int main() {
  ex::inline_scheduler concrete;
  ext::any_scheduler<> scheduler{concrete};
  check_sender_forms([&] { return erased_sender{ex::schedule(concrete)}; });

  check_sender_forms([&] { return ex::schedule(scheduler); });

  check_contracted_model_domain();
}
