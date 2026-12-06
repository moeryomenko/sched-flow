#include <sched-flow/ext/handoff.hpp>
#include <sched-flow/files.hpp>
#include <sched-flow/hosted.hpp>
#include <sched-flow/linux_uring.hpp>

#include <fcntl.h>
#include <unistd.h>

#include <array>
#include <chrono>
#include <concepts>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <memory>
#include <tuple>
#include <utility>
#include <variant>

namespace {
namespace ex = sched_flow::execution;
namespace ext = sched_flow::ext;
namespace io = sched_flow::io;
using context = io::linux_uring::file_context;
using namespace std::chrono_literals;

void check(bool valid, const char *message) {
  if (!valid) {
    std::fprintf(stderr, "%s\n", message);
    std::abort();
  }
}

constexpr std::size_t write_size = 4096;
using payload = std::array<std::byte, write_size>;

void check_write_result(io::transfer_result result) {
  check(result.bytes == write_size && result.end == io::end_condition::none,
        "FILE write result lost its byte count or end condition");
}

struct retained_write {
  io::transfer_result result;
};

using completion = std::variant<std::monostate, io::transfer_result,
                                ex::set_stopped_t, retained_write>;

struct receiver {
  using receiver_concept = ex::receiver_t;
  completion &outcome;

  void set_value(io::transfer_result result) && noexcept { complete(result); }
  void set_stopped() && noexcept { complete(ex::set_stopped_t{}); }

  template <class Packet, class Cause>
  void set_error(ext::delivery_error<Packet, Cause> error) && noexcept {
    using source = std::tuple<ex::set_value_t, io::transfer_result>;

    using stopped = std::tuple<ex::set_stopped_t>;

    const auto *write = std::get_if<source>(&error.source_outcome());
    check(write != nullptr, "delivery error did not preserve the FILE value");
    check(std::holds_alternative<stopped>(error.cause()),
          "delivery error did not preserve the closed destination's stop");
    complete(retained_write{std::get<1>(*write)});
  }

  void set_error(io::io_error error) && noexcept {
    std::fprintf(stderr, "unexpected FILE error: %d\n", error.code.value());
    std::abort();
  }
  void set_error(const std::exception_ptr &) && noexcept {
    check(false, "unexpected exception during FILE delivery");
  }

private:
  void complete(auto result) noexcept {
    check(outcome.index() == 0, "FILE delivery completed twice");
    outcome = result;
  }
};

void compare_delivery(context &owner, auto transfer, bool reject) {
  const auto close_stream = [](std::FILE *stream) { std::fclose(stream); };
  const std::unique_ptr<std::FILE, decltype(close_stream)> temporary{
      std::tmpfile(), close_stream};
  check(temporary != nullptr, "could not create disposable regular file");
  const int reader = ::fileno(temporary.get());
  const int writer = ::fcntl(reader, F_DUPFD_CLOEXEC, 0);
  check(writer >= 0, "could not duplicate temporary descriptor for FILE");
  auto file = owner.adopt_file(writer);
  check(file.has_value(), "FILE rejected the temporary regular file");

  payload input{};
  input.fill(std::byte{0x5a});
  input.front() = std::byte{0x12};
  input.back() = std::byte{0x34};
  const auto check_bytes = [&] {
    payload readback{};
    check(::pread(reader, readback.data(), readback.size(), 0) ==
                  static_cast<ssize_t>(readback.size()) &&
              readback == input,
          "independent readback did not match the FILE write");
  };

  ex::manual_execution_context destination;

  bool source_completed = false;
  auto source = ex::then(io::write_all_at(*file, input, 0),
                         [&](io::transfer_result result) noexcept {
                           check_write_result(result);
                           check_bytes();
                           source_completed = true;
                           // Seal the destination only after the FILE effect.
                           if (reject)
                             destination.finish();

                           return result;
                         });
  completion outcome;
  auto write =
      ex::connect(transfer(std::move(source), destination.get_scheduler()),
                  receiver{outcome});
  ex::start(write);
  const auto deadline = std::chrono::steady_clock::now() + 2s;
  while (!source_completed && outcome.index() == 0 &&
         std::chrono::steady_clock::now() < deadline)
    owner.wait_until(deadline);

  check(source_completed, "delivery settled without a completed FILE write");

  if (!reject) {
    check(outcome.index() == 0 && destination.run_one(),
          "successful FILE handoff bypassed the destination");
    const auto *result = std::get_if<io::transfer_result>(&outcome);
    check(result != nullptr, "open destination did not deliver the FILE value");
    check_write_result(*result);
  } else if constexpr (std::same_as<decltype(transfer),
                                    ext::deliver_on_preserving_t>) {
    const auto *retained = std::get_if<retained_write>(&outcome);
    check(retained != nullptr, "closed destination lost the preserving error");
    check_write_result(retained->result);
  } else {
    check(std::holds_alternative<ex::set_stopped_t>(outcome),
          "ordinary transfer did not expose only the destination stop");
  }

  check(!destination.run_one(), "FILE delivery left a destination callback");
  check_bytes();
}
} // namespace

int main() {
  auto owner = context::start();
  if (!owner) {
    std::fprintf(stderr, "FILE startup failed: %d\n", owner.error().value());
    return EXIT_FAILURE;
  }
  for (const bool reject : std::array{false, true}) {
    compare_delivery(*owner, ex::continues_on, reject);
    compare_delivery(*owner, ext::deliver_on_preserving, reject);
  }
}
