#include "device/commands.hpp"

#include <array>
#include <cstdio>
#include <cstdlib>
#include <limits>
#include <utility>

namespace {
using namespace sched_flow::io;
using namespace sched_flow::io::uring;

void check(bool value, const char *reason) {
  if (!value) {
    std::fprintf(stderr, "%s\n", reason);
    std::abort();
  }
}

class recording_provider final : public device_command_provider {
public:
  std::error_code
  submit(device_submission const &submission) noexcept override {
    ++submissions;
    last_submission = submission;

    return refusal;
  }

  std::optional<device_event> poll() noexcept override {
    return std::exchange(next_event, std::nullopt);
  }

  void event(device_evidence evidence) {
    check(last_submission.sequence != 0 && !next_event, "invalid test event");
    next_event = device_event{last_submission.sequence, evidence};
  }

  unsigned submissions{};
  std::error_code refusal;
  device_submission last_submission{};
  std::optional<device_event> next_event;
};

constexpr resource_identity target{1, 0, 7, 3};
constexpr device_request request{target, device_command::discard, {512, 512}};
constexpr device_authorization grant{
    target, device_command::discard, {512, 1024}, 512};

void rejects_requests_outside_the_grant() {
  recording_provider provider;

  device_commands disabled;
  check(disabled.submit(request) == std::errc::operation_not_supported &&
            disabled.active_bytes() == 0 && !disabled.poll(),
        "default profile was enabled");

  device_commands commands{provider, grant};

  const std::array unauthorized{
      device_request{{1, 0, 7, 4}, device_command::discard, {512, 512}},
      device_request{target, device_command::none, {512, 512}},
      device_request{target, device_command::discard, {0, 512}},
      device_request{target, device_command::discard, {1024, 1024}},
      device_request{target,
                     device_command::discard,
                     {1024, std::numeric_limits<std::uint64_t>::max()}},
  };
  for (auto const &candidate : unauthorized)
    check(commands.submit(candidate) == std::errc::permission_denied,
          "out-of-grant request was accepted");

  check(commands.submit({target, device_command::discard, {512, 0}}) ==
            std::errc::invalid_argument,
        "empty request was accepted");
  check(commands.submit({target, device_command::discard, {513, 512}}) ==
                std::errc::invalid_argument &&
            commands.submit({target, device_command::discard, {512, 511}}) ==
                std::errc::invalid_argument,
        "unaligned request was accepted");
  check(provider.submissions == 0 && commands.active_bytes() == 0,
        "a denied request reached the provider or kept credit");
}

void malformed_grants_fail_closed() {
  recording_provider provider;

  const auto max = std::numeric_limits<std::uint64_t>::max();

  const std::array invalid_grants{
      device_authorization{{}, device_command::discard, {512, 1024}, 512},
      device_authorization{target, device_command::none, {512, 1024}, 512},
      device_authorization{target, device_command::discard, {512, 1024}, 0},
      device_authorization{target, device_command::discard, {512, 0}, 512},
      device_authorization{target, device_command::discard, {1, 1024}, 512},
      device_authorization{target, device_command::discard, {max - 1, 2}, 1},
  };
  for (auto const &invalid : invalid_grants) {
    device_commands commands{provider, invalid};
    check(commands.submit(request) == std::errc::operation_not_supported,
          "invalid grant enabled the profile");
  }

  check(provider.submissions == 0, "an invalid grant reached the provider");
}

void retains_accounting_until_result_and_release() {
  recording_provider provider;
  device_commands commands{provider, grant};

  const device_request last_block{target, device_command::discard, {1024, 512}};
  check(!commands.submit(last_block) &&
            provider.last_submission.request == last_block,
        "last authorized block was not submitted verbatim");
  check(commands.active_bytes() == 512 && !commands.poll(),
        "an outstanding request lost credit");
  check(commands.submit(request) == std::errc::device_or_resource_busy &&
            provider.submissions == 1,
        "a second command exceeded the one-request bound");
  provider.event(device_result{});

  check(!commands.poll() && commands.active_bytes() == 512,
        "a result alone permitted delivery or credit reuse");

  provider.event(device_release{});

  const auto success = commands.poll();
  check(success && success->has_value() && commands.active_bytes() == 0 &&
            !commands.poll(),
        "command success and release did not retire exactly once");

  const auto first_sequence = provider.last_submission.sequence;
  check(!commands.submit(request) &&
            provider.last_submission.sequence != first_sequence,
        "new command could not start with a fresh identity");

  provider.event(device_release{});

  check(!commands.poll() && commands.active_bytes() == 512,
        "release alone permitted delivery or credit reuse");

  provider.event(device_result{std::unexpected(device_error{
      std::make_error_code(std::errc::io_error), effect_state::unknown})});

  const auto failure = commands.poll();
  check(failure && !*failure && failure->error().code == std::errc::io_error &&
            failure->error().effects == effect_state::unknown &&
            commands.active_bytes() == 0 && provider.submissions == 2,
        "an uncertain error was altered or retried");
}

void provider_refusal_leaves_no_effect_or_credit() {
  recording_provider provider;
  device_commands commands{provider, grant};

  provider.refusal = std::make_error_code(std::errc::operation_not_supported);

  check(commands.submit(request) == std::errc::operation_not_supported &&
            commands.active_bytes() == 0 && !commands.poll() &&
            provider.submissions == 1,
        "precommit provider refusal created an outstanding obligation");
}
} // namespace

int main() {
  rejects_requests_outside_the_grant();

  malformed_grants_fail_closed();

  retains_accounting_until_result_and_release();

  provider_refusal_leaves_no_effect_or_credit();
}
