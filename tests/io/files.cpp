#include "file_provider.hpp"
#include "ring.hpp"

#include <sched-flow/linux_uring.hpp>

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cerrno>
#include <chrono>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <latch>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <variant>
#include <vector>

namespace {
constexpr auto chunk = std::size_t{64} * 1024;
unsigned writes = 0;
unsigned reads = 0;
unsigned zero_write = 0;
unsigned short_write = 0;
unsigned failed_write = 0;
unsigned syncs = 0;
unsigned last_sync_flags = 0;
unsigned writes_at_sync = 0;
unsigned polled_writes = 0;
unsigned polled_reads = 0;
unsigned normal_syncs = 0;
unsigned normal_closes = 0;
unsigned native_cancels = 0;
unsigned control_setup_flags = 0;
unsigned storage_setup_flags = 0;
unsigned control_features = 0;
unsigned storage_features = 0;
int sqpoll_fd = -1;
unsigned minimum_wait_calls = 0;
std::latch *park_entered = nullptr;
} // namespace

// Rewrite selected SQEs at real submission to get kernel zero/error CQEs
// without exhausting a host device or forging completion records.
extern "C" int
// NOLINTNEXTLINE(bugprone-reserved-identifier)
__real_io_uring_submit(io_uring *ring) noexcept;
extern "C" int
// NOLINTNEXTLINE(bugprone-reserved-identifier)
__wrap_io_uring_submit(io_uring *ring) noexcept {
  if (ring->flags & IORING_SETUP_IOPOLL) {
    storage_setup_flags = ring->flags;
    storage_features = ring->features;
  } else {
    control_setup_flags = ring->flags;
    control_features = ring->features;
    if (ring->flags & IORING_SETUP_SQPOLL)
      sqpoll_fd = ring->ring_fd;
  }
  for (auto index = ring->sq.sqe_head; index != ring->sq.sqe_tail; ++index) {
    auto &sqe = ring->sq.sqes[index & ring->sq.ring_mask];
    if (sqe.opcode == IORING_OP_READ) {
      ++reads;
      if (ring->flags & IORING_SETUP_IOPOLL)
        ++polled_reads;
    }
    if (sqe.opcode == IORING_OP_FSYNC) {
      ++syncs;
      if (!(ring->flags & IORING_SETUP_IOPOLL))
        ++normal_syncs;
      last_sync_flags = sqe.fsync_flags;
      writes_at_sync = writes;
    }
    if (sqe.opcode == IORING_OP_WRITE) {
      ++writes;
      if (ring->flags & IORING_SETUP_IOPOLL)
        ++polled_writes;
      if (writes == zero_write)
        sqe.len = 0;
      if (writes == short_write)
        sqe.len = 1;
      if (writes == failed_write)
        sqe.fd = -1;
    }
    if (sqe.opcode == IORING_OP_CLOSE && !(ring->flags & IORING_SETUP_IOPOLL))
      ++normal_closes;
    if (sqe.opcode == IORING_OP_ASYNC_CANCEL)
      ++native_cancels;
  }
  return __real_io_uring_submit(ring);
}

extern "C" int
// NOLINTNEXTLINE(bugprone-reserved-identifier)
__real_io_uring_wait_cqe_timeout(io_uring *, io_uring_cqe **,
                                 __kernel_timespec *) noexcept;
extern "C" int
// NOLINTNEXTLINE(bugprone-reserved-identifier)
__wrap_io_uring_wait_cqe_timeout(io_uring *ring, io_uring_cqe **entry,
                                 __kernel_timespec *timeout) noexcept {
  if (auto *entered = std::exchange(park_entered, nullptr))
    entered->count_down();
  return __real_io_uring_wait_cqe_timeout(ring, entry, timeout);
}

#ifdef IORING_FEAT_MIN_TIMEOUT
extern "C" int
// NOLINTNEXTLINE(bugprone-reserved-identifier)
__real_io_uring_wait_cqes_min_timeout(io_uring *, io_uring_cqe **, unsigned,
                                      __kernel_timespec *, unsigned,
                                      sigset_t *) noexcept;
extern "C" int
// NOLINTNEXTLINE(bugprone-reserved-identifier)
__wrap_io_uring_wait_cqes_min_timeout(io_uring *ring, io_uring_cqe **entry,
                                      unsigned count,
                                      __kernel_timespec *timeout,
                                      unsigned delay, sigset_t *mask) noexcept {
  ++minimum_wait_calls;
  if (auto *entered = std::exchange(park_entered, nullptr))
    entered->count_down();
  return __real_io_uring_wait_cqes_min_timeout(ring, entry, count, timeout,
                                               delay, mask);
}
#endif

namespace {
using namespace sched_flow;
using namespace sched_flow::io;
using namespace sched_flow::io::uring;
using namespace std::chrono_literals;

void check(bool value, char const *message) {
  if (!value) {
    std::fprintf(stderr, "%s\n", message);
    std::abort();
  }
}

template <typename T> struct observation {
  std::variant<std::monostate, T, io_error, stopped> result{};
  unsigned *sequence{};
  unsigned delivered{};
};

template <typename T> struct receiver {
  using receiver_concept = execution::receiver_t;
  observation<T> *status;
  struct environment {
    inplace_stop_token token;
    auto query(get_stop_token_t) const noexcept { return token; }
  };
  inplace_stop_token token{};
  auto get_env() const noexcept { return environment{token}; }

  void set_value(T value) && noexcept { finish(std::move(value)); }
  void set_value() && noexcept { finish(T{}); }
  void set_error(io_error error) && noexcept { finish(error); }
  void set_stopped() && noexcept { finish(stopped{}); }

private:
  void finish(auto value) noexcept {
    check(status->result.index() == 0, "delivered twice");
    status->result = std::move(value);
    if (status->sequence)
      status->delivered = ++*status->sequence;
  }
};

class polling_work final : public owner_work {
public:
  bool service_one(phase) noexcept override { return false; }
  bool pending() noexcept override { return true; }
  std::optional<io::uring::clock::time_point> deadline() noexcept override {
    return std::nullopt;
  }
};

void drive(ring_owner &ring, auto settled) {
  polling_work work;
  const auto until = io::uring::clock::now() + 2s;
  while (!settled() && io::uring::clock::now() < until)
    static_cast<void>(ring.run_one(work));
  check(settled(), "file operation did not settle");
}

template <typename T = transfer_result>
auto run(ring_owner &ring, auto sender) {
  observation<T> status;
  auto operation = execution::connect(std::move(sender), receiver<T>{&status});
  execution::start(operation);
  drive(ring, [&] { return status.result.index() != 0; });
  return status.result;
}

int make_file() {
  char path[] = "./sched-flow-file-XXXXXX";
  const int fd = ::mkostemp(path, O_CLOEXEC);
  check(fd >= 0 && ::unlink(path) == 0, "could not own temporary descriptor");
  return fd;
}

void polling_configuration() {
  using namespace sched_flow::io::linux_uring;
  const auto combined = file_context::start_polling_development_probe(
      {.sqpoll_idle = 1ms, .iopoll = true});
  check(!combined && combined.error() == std::errc::invalid_argument,
        "combined SQPOLL and IOPOLL was not rejected before setup");
  const auto unbatched = file_context::start_polling_development_probe(
      {.minimum_wait = {.completions = 1, .delay = 50us}});
  check(!unbatched && unbatched.error() == std::errc::invalid_argument,
        "a minimum wait without batching was accepted");
  const auto workers = file_context::start_polling_development_probe(
      {.workers = io_worker_limits{0, 1}});
  check(!workers && workers.error() == std::errc::invalid_argument,
        "a partial worker limit was accepted");
  const auto excessive = file_context::start_polling_development_probe(
      {.minimum_wait = {.completions = 2, .delay = 1001us}});
  check(!excessive && excessive.error() == std::errc::invalid_argument,
        "excessive minimum wait was accepted");
  ring_owner ring{{.polling = {.iopoll = true}}};
  const auto pinned = ring.start({"6.12", "unqualified"});
  check(!pinned && pinned.error().stage == startup_stage::polling_profile,
        "optional polling profile was accepted for pinned startup");
  const auto wrong_identity = file_context::start_polling(
      "7.3.6-arch1-2", "#wrong", {.sqpoll_idle = 1ms});
  check(!wrong_identity &&
            wrong_identity.error() == std::errc::operation_not_supported,
        "qualified SQPOLL accepted the wrong kernel build");
  const auto unqualified_batch = file_context::start_polling(
      "7.3.6-arch1-2", "#wrong",
      {.minimum_wait = {.completions = 4, .delay = 100us}});
  check(!unqualified_batch &&
            unqualified_batch.error() == std::errc::operation_not_supported,
        "unqualified minimum wait enabled for pinned startup");
  const auto missing_wait = file_context::start_polling_development_probe(
      {.separate_batch_issuer = true});
  check(!missing_wait && missing_wait.error() == std::errc::invalid_argument,
        "separate issuer accepted without minimum wait");
  const auto mixed = file_context::start_polling_development_probe(
      {.iopoll = true,
       .minimum_wait = {4, 100us},
       .separate_batch_issuer = true});
  check(!mixed && mixed.error() == std::errc::invalid_argument,
        "separate issuer composed with IOPOLL");
}

bool polling_live(std::string_view mode, std::optional<baseline_pin> pin = {}) {
  using namespace sched_flow::io::linux_uring;
  const bool storage = mode.starts_with("poll-iopoll");
  const bool sqpoll = mode.starts_with("poll-sqpoll");
  const bool batch = mode.contains("-batch");
  const bool workers = mode.ends_with("-workers");
  const auto family = storage  ? std::string_view{"poll-iopoll"}
                      : sqpoll ? std::string_view{"poll-sqpoll"}
                               : std::string_view{"poll-normal"};
  mode.remove_prefix(family.size());
  check(mode == "" || mode == "-batch" || mode == "-workers" ||
            mode == "-batch-workers",
        "unknown polling test configuration");
  const polling_options options{
      .sqpoll_idle = sqpoll ? 1ms : 0ms,
      .iopoll = storage,
      .minimum_wait =
          batch ? minimum_wait_batch{4, 100us} : minimum_wait_batch{},
      .workers =
          workers ? std::optional{io_worker_limits{2, 1}} : std::nullopt};
  auto opened = !pin ? file_context::start_polling_development_probe(options)
                : batch || storage
                    ? file_context::start_polling_development_probe(
                          pin->kernel_release, pin->kernel_build, options)
                    : file_context::start_polling(pin->kernel_release,
                                                  pin->kernel_build, options);
  if (!opened) {
    std::fprintf(stderr, "%.*s%.*s setup refused: errno=%d (%s)\n",
                 static_cast<int>(family.size()), family.data(),
                 static_cast<int>(mode.size()), mode.data(),
                 opened.error().value(), opened.error().message().c_str());
    std::exit(1);
  }
  auto &context = *opened;
  const auto caps = context.polling();
  check(caps.sqpoll == sqpoll && caps.iopoll == storage &&
            caps.minimum_wait.delay == options.minimum_wait.delay &&
            caps.minimum_wait.completions == options.minimum_wait.completions &&
            !caps.batch_issuer_threads && !caps.batch_sq_entries &&
            !caps.batch_cq_entries && !caps.batch_bridge_entries,
        "enabled polling settings differ from accepted configuration");
  if (options.workers)
    check(caps.control_workers && caps.control_workers->bounded == 2 &&
              caps.control_workers->unbounded == 1 &&
              (storage ? caps.storage_workers &&
                             caps.storage_workers->bounded == 2 &&
                             caps.storage_workers->unbounded == 1
                       : !caps.storage_workers),
          "reported io-wq maxima did not match the test provision");
  else
    check(!caps.control_workers && !caps.storage_workers,
          "untested limits were reported as effective");

  if (batch) {
    check(minimum_wait_calls == 1, "no startup probe of minimum wait");
    const auto now = io::uring::clock::now();
    context.wait_until(now + 1us);
    check(minimum_wait_calls == 1, "minimum wait masked a near deadline");
    const auto cutoff = io::uring::clock::now() + 1s;
    while (minimum_wait_calls == 1 && io::uring::clock::now() < cutoff)
      context.wait_until(io::uring::clock::now() + 1ms);
    check(minimum_wait_calls == 2, "idle wait did not use configured batching");
  }
  if (sqpoll)
    std::this_thread::sleep_for(20ms); // Exercise a wake after the idle window.

  int fd = make_file();
  if (storage) {
    const auto buffered = context.adopt_file(fd);
    check(!buffered &&
              buffered.error().code == std::errc::operation_not_supported &&
              ::fcntl(fd, F_GETFD) != -1,
          "IOPOLL accepted buffered I/O or consumed its descriptor");
    check(::close(fd) == 0, "could not close rejected descriptor");
    char path[] = "./sched-flow-poll-XXXXXX";
    const auto original = ::mkstemp(path);
    check(original >= 0, "could not create process-owned IOPOLL fixture");
    fd = ::open(path, O_DIRECT | O_RDWR | O_CLOEXEC);
    check(::unlink(path) == 0 && ::close(original) == 0 && fd >= 0,
          "fixture does not support O_DIRECT");
    struct statx info{};
    check(::statx(fd, "", AT_EMPTY_PATH, STATX_DIOALIGN, &info) == 0 &&
              (info.stx_mask & STATX_DIOALIGN) && info.stx_dio_mem_align &&
              info.stx_dio_offset_align &&
              chunk % info.stx_dio_mem_align == 0 &&
              chunk % info.stx_dio_offset_align == 0,
          "fixture does not support the aligned test requests");
    check(::posix_fallocate(fd, 0, 3 * chunk) == 0,
          "could not preallocate regular-file IOPOLL fixture");
  }
  auto file = context.adopt_file(fd).value();
  auto drive_context = [&](auto settled) {
    const auto until = io::uring::clock::now() + 2s;
    while (!settled() && io::uring::clock::now() < until)
      context.poll();
    check(settled(), "configured context did not retire pending work");
  };
  observation<bool> initial_sync;
  auto prepare =
      execution::connect(sync_all(file), receiver<bool>{&initial_sync});
  std::latch parked{1};
  park_entered = &parked;
  io::uring::clock::time_point offered;
  std::jthread producer{[&] {
    parked.wait();
    offered = io::uring::clock::now();
    execution::start(prepare);
  }};
  const auto cutoff = io::uring::clock::now() + 2s;
  while (!initial_sync.result.index() && io::uring::clock::now() < cutoff)
    context.wait_until(cutoff);
  const auto observed = io::uring::clock::now();
  check(initial_sync.result.index() != 0, "parked owner missed a remote offer");
  producer.join();
  check(std::holds_alternative<bool>(initial_sync.result) && normal_syncs == 1,
        "initial durability operation did not use the normal service");
  std::printf("development single remote sync offer-to-delivery: %lld ns\n",
              static_cast<long long>(
                  std::chrono::duration_cast<std::chrono::nanoseconds>(
                      observed - offered)
                      .count()));

  const auto backing = std::unique_ptr<void, decltype(&std::free)>{
      std::aligned_alloc(chunk, 2 * chunk), std::free};
  check(backing != nullptr, "could not allocate file I/O buffer");
  auto bytes =
      mutable_buffer{static_cast<std::byte *>(backing.get()), 2 * chunk};
  std::ranges::fill(bytes, std::byte{1});
  observation<transfer_result> written;
  observation<bool> fenced;
  auto write = execution::connect(write_all_at(file, bytes.first(chunk), 0),
                                  receiver<transfer_result>{&written});
  auto fence = execution::connect(sync_data(file), receiver<bool>{&fenced});
  execution::start(write);
  execution::start(fence);
  drive_context(
      [&] { return written.result.index() && fenced.result.index(); });
  if (const auto *failure = std::get_if<io_error>(&written.result))
    std::fprintf(stderr, "fixture transfer failed: %s (%d)\n",
                 failure->code.message().c_str(), failure->code.value());
  const auto *write_result = std::get_if<transfer_result>(&written.result);
  check(write_result && write_result->bytes == chunk &&
            std::holds_alternative<bool>(fenced.result) && normal_syncs == 2 &&
            writes_at_sync == 1 && polled_writes == (storage ? 1U : 0U),
        "transfer routing or companion durability fence failed");

  std::ranges::fill(bytes, std::byte{0});
  observation<transfer_result> readback;
  auto read = execution::connect(read_exactly_at(file, bytes.first(chunk), 0),
                                 receiver<transfer_result>{&readback});
  execution::start(read);
  drive_context([&] { return readback.result.index() != 0; });
  const auto *received = std::get_if<transfer_result>(&readback.result);
  if (const auto *failure = std::get_if<io_error>(&readback.result))
    std::fprintf(stderr, "fixture readback failed: %s (%d)\n",
                 failure->code.message().c_str(), failure->code.value());
  check(reads == 1 && polled_reads == (storage ? 1U : 0U),
        "native read was routed incorrectly or replayed");
  if (received)
    check(received->bytes == chunk && std::ranges::all_of(bytes.first(chunk),
                                                          [](auto value) {
                                                            return value ==
                                                                   std::byte{1};
                                                          }),
          "file readback did not match the written bytes");
  else
    check(storage && std::holds_alternative<io_error>(readback.result),
          "normal ring lost readback");

  inplace_stop_source stop;
  observation<transfer_result> interrupted;
  observation<bool> closed;
  auto pending = execution::connect(
      write_all_at(file, bytes, chunk),
      receiver<transfer_result>{&interrupted, stop.get_token()});
  auto closing = execution::connect(close(file), receiver<bool>{&closed});
  execution::start(pending);
  drive_context([&] { return writes == 2; });
  check(stop.request_stop(), "could not request postcommit stop");
  execution::start(closing);
  check(::fcntl(fd, F_GETFD) != -1, "close preceded native retirement");
  drive_context([&] { return closed.result.index() != 0; });
  const auto *failure = std::get_if<io_error>(&interrupted.result);
  check(failure && failure->stop == stop_reason::requested &&
            failure->confirmed_bytes <= chunk && writes == 2 &&
            native_cancels == (storage ? 0U : 1U) &&
            std::holds_alternative<bool>(closed.result) && normal_closes == 1 &&
            ::fcntl(fd, F_GETFD) == -1 && errno == EBADF,
        "stop or companion close failed to drain native obligations");
  if (!storage) {
    const int second_fd = make_file();
    auto second = context.adopt_file(second_fd).value();
    observation<transfer_result> interrupted_by_close;
    auto active =
        execution::connect(write_all_at(second, bytes, 0),
                           receiver<transfer_result>{&interrupted_by_close});
    execution::start(active);
    drive_context([&] { return writes == 3; });
    second = {};
    drive_context([&] {
      return interrupted_by_close.result.index() &&
             ::fcntl(second_fd, F_GETFD) == -1;
    });
    const auto *shutdown_error =
        std::get_if<io_error>(&interrupted_by_close.result);
    check(shutdown_error && shutdown_error->stop == stop_reason::shutdown &&
              shutdown_error->confirmed_bytes <= chunk && writes == 3 &&
              native_cancels == 2 && normal_closes == 2,
          "last-handle shutdown did not retire the committed target");
  }
  std::puts("FILE polling profile: write, fence, stop and close passed");
  std::printf(
      "control: flags=%#x features=%#x; storage: flags=%#x features=%#x\n",
      control_setup_flags, control_features, storage_setup_flags,
      storage_features);
  if (sqpoll) {
    const auto path = "/proc/self/fdinfo/" + std::to_string(sqpoll_fd);
    const auto close_info = [](std::FILE *stream) { std::fclose(stream); };
    auto info = std::unique_ptr<std::FILE, decltype(close_info)>{
        std::fopen(path.c_str(), "r"), close_info};
    if (info) {
      std::array<char, 256> line{};
      while (std::fgets(line.data(), line.size(), info.get()))
        if (std::string_view{line.data()}.starts_with("Sq"))
          std::fputs(line.data(), stdout);
    }
  }
  return received != nullptr;
}

void positional(ring_owner &ring, native_service &service) {
  const auto fd = make_file();
  auto attached = files::attach(service, fd);
  check(attached.has_value(), "regular file attachment failed");
  auto file = std::move(*attached);
  const std::array input{std::byte{1}, std::byte{2}, std::byte{3}};
  std::array<std::byte, 4> bytes{};
  short_write = writes + 1;
  check(std::get<transfer_result>(run(ring, write_some_at(file, input, 0)))
                    .bytes == 1 &&
            writes == short_write,
        "positive short write-some did not complete as one request");
  short_write = writes + 1;
  check(std::get<transfer_result>(run(ring, write_all_at(file, input, 0)))
                    .bytes == input.size() &&
            writes == short_write + 1,
        "write-all did not complete");
  auto short_read =
      std::get<transfer_result>(run(ring, read_some_at(file, bytes, 0)));
  check(short_read.bytes == 3 && short_read.end == end_condition::none &&
            std::equal(input.begin(), input.end(), bytes.begin()),
        "positive short read was treated as EOF");
  check(
      std::get<transfer_result>(run(ring, read_some_at(file, bytes, 3))).end ==
          end_condition::end_of_stream,
      "nonempty zero read was not EOF");
  const auto before_empty = reads;
  check(std::get<transfer_result>(run(ring, read_some_at(file, {}, 3))).end ==
                end_condition::none &&
            reads == before_empty,
        "empty read claimed EOF");
  auto eof = std::get<io_error>(run(ring, read_exactly_at(file, bytes, 0)));
  check(eof.code == make_error_code(file_errc::unexpected_eof) &&
            eof.confirmed_bytes == 3 &&
            eof.effects == effect_state::confirmed_prefix &&
            eof.identity.valid(),
        "incomplete exact read lost confirmed progress");
  auto const before_reads = reads;
  auto overflow = std::get<io_error>(
      run(ring, write_some_at(file, input,
                              std::numeric_limits<std::int64_t>::max())));
  check(overflow.code == std::errc::value_too_large &&
            overflow.effects == effect_state::none &&
            overflow.identity.native_id == 0,
        "unrepresentable file range reached native I/O");

  auto sentinel = std::get<io_error>(run(
      ring, read_some_at(file, {}, std::numeric_limits<std::uint64_t>::max())));
  check(sentinel.code == std::errc::value_too_large && reads == before_reads,
        "current-position sentinel was accepted");

  zero_write = writes + 1;
  const auto zero =
      std::get<io_error>(run(ring, write_some_at(file, input, 0)));
  check(writes == zero_write &&
            zero.code == make_error_code(file_errc::no_progress) &&
            zero.effects == effect_state::none && zero.confirmed_bytes == 0,
        "nonempty zero write did not report no progress");
  short_write = writes + 1;
  zero_write = writes + 2;
  const auto no_more =
      std::get<io_error>(run(ring, write_all_at(file, input, 0)));
  check(writes == zero_write &&
            no_more.code == make_error_code(file_errc::no_progress) &&
            no_more.confirmed_bytes == 1 &&
            no_more.effects == effect_state::confirmed_prefix,
        "zero write-all suffix lost its initial short write");

  const auto expired = std::get<io_error>(
      run(ring, read_some_at(file, bytes, 0,
                             {.deadline = io::uring::clock::now() - 1s})));
  check(expired.code == std::errc::timed_out &&
            expired.stop == stop_reason::deadline &&
            expired.effects == effect_state::none && reads == before_reads,
        "expired deadline did not prevent native submission");

  inplace_stop_source stop;
  check(stop.request_stop(), "could not set precommit stop");
  observation<transfer_result> stopped_read;
  auto stopped_op = execution::connect(
      read_some_at(file, {}, 0),
      receiver<transfer_result>{&stopped_read, stop.get_token()});
  execution::start(stopped_op);
  drive(ring, [&] { return stopped_read.result.index() != 0; });
  check(std::holds_alternative<stopped>(stopped_read.result) &&
            reads == before_reads,
        "empty operation bypassed precommit stop");

  memory::root_account root;
  memory::unit_slot slot{root};
  std::array reservations{memory::reservation{}};
  const std::array requests{
      memory::reserve_request{&slot, bytes, bytes.size()}};
  check(root.configure(bytes.size(), 1, 1).has_value() &&
            root.try_reserve(requests, reservations).has_value(),
        "owned read lease reservation failed");
  {
    auto owned = std::get<owned_read_result>(run<owned_read_result>(
        ring, read_owned_at(file, reservations[0].materialize(), 1)));
    const auto view = owned.view();
    check(!slot.idle() && owned.offset == 0 && owned.bytes == 2 && view &&
              !view->empty() && view->front() == input[1],
          "owned read lost its lease or reported a file offset as a buffer "
          "offset");
  }
  check(slot.idle(), "owned read retained the lease after result destruction");

  check(std::holds_alternative<bool>(run<bool>(ring, close(file))) &&
            ::fcntl(fd, F_GETFD) == -1 && errno == EBADF,
        "close completed before the descriptor retired");
  std::puts("positional short/zero, overflow, stop, lease and close passed");
}

void ordering_and_close(ring_owner &ring, native_service &service) {
  const auto fd = make_file();
  auto file = files::attach(service, fd).value();
  std::vector<std::byte> older(2 * chunk, std::byte{1});
  std::vector<std::byte> younger(chunk, std::byte{2});
  std::vector<std::byte> bytes(chunk);
  unsigned sequence = 0;
  observation<transfer_result> first{.sequence = &sequence};
  observation<transfer_result> second{.sequence = &sequence};
  observation<transfer_result> readback{.sequence = &sequence};
  auto a = execution::connect(write_all_at(file, older, 0),
                              receiver<transfer_result>{&first});
  const auto first_suffix = writes + 1;
  execution::start(a);
  drive(ring, [&] { return writes == first_suffix; });
  check(first.result.index() == 0, "write-all completed after only one suffix");
  auto b =
      execution::connect(write_some_at(file, younger, chunk, {.priority = 255}),
                         receiver<transfer_result>{&second});
  auto read =
      execution::connect(read_exactly_at(file, bytes, chunk, {.priority = 255}),
                         receiver<transfer_result>{&readback});
  execution::start(b);
  execution::start(read);
  drive(ring, [&] { return readback.delivered != 0; });
  check(first.delivered < second.delivered &&
            second.delivered < readback.delivered &&
            std::get<transfer_result>(first.result).bytes == older.size() &&
            std::get<transfer_result>(second.result).bytes == younger.size(),
        "younger overlapping write passed an admitted logical suffix");
  check(std::get<transfer_result>(readback.result).bytes == chunk &&
            bytes == younger,
        "overlapping write/readback did not follow logical ordering");

  // Sealing after submission cannot retire the descriptor or caller's
  // borrowed payload until the target and any cancellation CQEs retire.
  sequence = 0;
  observation<transfer_result> interrupted{.sequence = &sequence};
  observation<bool> resolved{.sequence = &sequence};
  auto pending = execution::connect(write_all_at(file, older, 0),
                                    receiver<transfer_result>{&interrupted});
  auto closing = execution::connect(close(file), receiver<bool>{&resolved});
  const auto next_write = writes + 1;
  execution::start(pending);
  drive(ring, [&] { return writes == next_write; });
  execution::start(closing);
  check(::fcntl(fd, F_GETFD) != -1,
        "close released the descriptor before driving native retirement");
  drive(ring, [&] { return resolved.delivered != 0; });
  const auto &failure = std::get<io_error>(interrupted.result);
  check(interrupted.delivered && interrupted.delivered < resolved.delivered &&
            failure.stop == stop_reason::shutdown &&
            failure.confirmed_bytes <= chunk && writes == next_write &&
            ::fcntl(fd, F_GETFD) == -1 && errno == EBADF,
        "close let a suffix commit after sealing or retired ahead of the "
        "transfer");
  std::puts(
      "overlap ordering across two native requests and racing close passed");
}

void direct_io(ring_owner &ring, native_service &service) {
  char path[] = "./sched-flow-direct-XXXXXX";
  auto const ordinary = ::mkstemp(path);
  check(ordinary >= 0, "could not create named temporary file");
  const auto fd = ::open(path, O_DIRECT | O_RDWR | O_CLOEXEC);
  check(::unlink(path) == 0 && ::close(ordinary) == 0 && fd >= 0,
        "temporary filesystem did not permit O_DIRECT");
  struct statx info{};
  check(::statx(fd, "", AT_EMPTY_PATH, STATX_DIOALIGN, &info) == 0 &&
            (info.stx_mask & STATX_DIOALIGN) && info.stx_dio_offset_align &&
            std::has_single_bit(info.stx_dio_mem_align),
        "temporary filesystem did not report direct I/O alignment");
  const auto alignment = static_cast<std::size_t>(info.stx_dio_offset_align);
  check(alignment > 1 && chunk % alignment == 0 &&
            chunk % info.stx_dio_mem_align == 0,
        "direct test requires a 64 KiB device cap divisible by reported "
        "alignments");
  auto backing = std::unique_ptr<void, decltype(&std::free)>{
      std::aligned_alloc(
          std::max<std::size_t>(info.stx_dio_mem_align, alignof(void *)),
          2 * chunk),
      std::free};
  check(backing != nullptr, "could not allocate aligned direct I/O buffer");
  auto bytes =
      mutable_buffer{static_cast<std::byte *>(backing.get()), 2 * chunk};
  std::ranges::fill(bytes, std::byte{1});
  check(::ftruncate(fd, static_cast<off_t>(alignment + 1)) == 0,
        "failed to create unaligned EOF");
  auto file = files::attach(service, fd).value();
  const auto before = reads;
  const auto unaligned = std::get<io_error>(
      run(ring, read_exactly_at(file, bytes.first(2 * alignment), 0)));
  check(
      unaligned.code == make_error_code(file_errc::unaligned_direct_suffix) &&
          unaligned.confirmed_bytes == alignment + 1 &&
          unaligned.effects == effect_state::confirmed_prefix &&
          unaligned.identity.native_id != 0 && reads == before + 1,
      "unaligned direct suffix reached the kernel or lost its native progress");
  const auto bad_start = std::get<io_error>(
      run(ring, read_some_at(file, bytes.first(alignment), 1)));
  check(bad_start.code == std::errc::invalid_argument &&
            bad_start.effects == effect_state::none && reads == before + 1,
        "invalid direct starting offset reached the kernel");

  failed_write = writes + 2;
  const auto error =
      std::get<io_error>(run(ring, write_all_at(file, bytes, 0)));
  check(writes == failed_write &&
            error.code == std::errc::bad_file_descriptor &&
            error.confirmed_bytes == chunk &&
            error.effects == effect_state::unknown,
        "failed direct write lost confirmed effects or claimed certainty for "
        "suffix");
  check(std::holds_alternative<bool>(run<bool>(ring, close(file))),
        "direct file did not retire");
  std::puts("native direct short result, invalid suffix and unknown write "
            "effects passed");
}

void attachment_and_last_handle(ring_owner &ring, native_service &service) {
  const auto fd = make_file();
  const auto flags = ::fcntl(fd, F_GETFL);
  check(flags != -1 &&
            ::fcntl(fd, F_SETFL, static_cast<unsigned>(flags) | O_APPEND) == 0,
        "could not set append mode");
  const auto rejected = files::attach(service, fd);
  check(!rejected && rejected.error().code == std::errc::invalid_argument &&
            ::fcntl(fd, F_GETFD) != -1,
        "append descriptor accepted or ownership lost on rejection");
  check(::fcntl(fd, F_SETFL, flags) == 0, "could not clear append mode");
  {
    auto file = files::attach(service, fd).value();
    check(static_cast<bool>(file), "no file control to clean up");
  }
  drive(ring, [&] { return service.quiescent(); });
  check(::fcntl(fd, F_GETFD) == -1 && errno == EBADF,
        "last handle did not retire the descriptor");
}

void durability(ring_owner &ring, native_service &service) {
  const auto fd = make_file();
  auto file = files::attach(service, fd).value();
  const std::array input{std::byte{1}, std::byte{2}, std::byte{3}};
  const auto before_sync = syncs;
  const auto before_write = writes;
  unsigned sequence = 0;
  observation<transfer_result> written{.sequence = &sequence};
  observation<bool> fenced{.sequence = &sequence};
  observation<transfer_result> later{.sequence = &sequence};
  auto first = execution::connect(write_some_at(file, input, 0),
                                  receiver<transfer_result>{&written});
  auto fence = execution::connect(sync_data(file), receiver<bool>{&fenced});
  auto second =
      execution::connect(write_all_at(file, input, 32, {.priority = 255}),
                         receiver<transfer_result>{&later});
  short_write = before_write + 1;
  execution::start(first);
  execution::start(fence);
  execution::start(second);
  drive(ring, [&] {
    return written.delivered && fenced.delivered && later.delivered;
  });
  check(
      std::get<transfer_result>(written.result).bytes == 1 &&
          std::holds_alternative<bool>(fenced.result) &&
          std::get<transfer_result>(later.result).bytes == input.size() &&
          syncs == before_sync + 1 && writes_at_sync == before_write + 1 &&
          last_sync_flags == IORING_FSYNC_DATASYNC,
      "queued short-some write was not covered before the later native write");
  check(std::holds_alternative<bool>(run<bool>(ring, sync_all(file))) &&
            syncs == before_sync + 2 && last_sync_flags == 0,
        "sync_all did not perform native full synchronization");

  inplace_stop_source stop;
  check(stop.request_stop(), "could not set sync precommit stop");
  observation<bool> stopped_result;
  auto canceled = execution::connect(
      sync_data(file), receiver<bool>{&stopped_result, stop.get_token()});
  execution::start(canceled);
  drive(ring, [&] { return stopped_result.result.index() != 0; });
  check(std::holds_alternative<stopped>(stopped_result.result) &&
            syncs == before_sync + 2,
        "pre-stopped synchronization submitted I/O");
  const auto deadline = std::get<io_error>(run<bool>(
      ring, sync_all(file, {.deadline = io::uring::clock::now() - 1s})));
  check(deadline.code == std::errc::timed_out &&
            deadline.operation == operation_kind::sync_all &&
            deadline.stop == stop_reason::deadline &&
            deadline.effects == effect_state::none &&
            deadline.identity.native_id == 0 && syncs == before_sync + 2,
        "expired synchronization submitted I/O or lost deadline attribution");
  check(std::holds_alternative<bool>(run<bool>(ring, close(file))),
        "synchronized file did not retire");
  std::puts(
      "native sync_data and sync_all, short writes and precommit stop passed");
}
} // namespace

int main(int argc, char **argv) try {
  if (argc == 2 && std::string_view{argv[1]} == "poll-config") {
    polling_configuration();
    return 0;
  }
  if (argc == 2 || argc == 4) {
    const std::string_view mode{argv[1]};
    if (mode.starts_with("poll-normal") || mode.starts_with("poll-sqpoll") ||
        mode.starts_with("poll-iopoll")) {
      return (argc == 4 ? polling_live(mode, baseline_pin{argv[2], argv[3]})
                        : polling_live(mode))
                 ? 0
                 : 1;
    }
  }
  ring_owner ring{{}};
  device_group device{{8, chunk}, {&ring}};
  native_service service{ring, device};
  const auto started = argc == 4 && std::string_view{argv[1]} == "pinned"
                           ? ring.start({argv[2], argv[3]})
                           : ring.start_development_probe();
  if (!started) {
    std::fprintf(stderr, "file test startup refused: stage=%d errno=%d\n",
                 static_cast<int>(started.error().stage),
                 started.error().native_error);
    return 1;
  }
  positional(ring, service);
  ordering_and_close(ring, service);
  direct_io(ring, service);
  attachment_and_last_handle(ring, service);
  durability(ring, service);
  check(service.quiescent(), "FILE left native obligations after close");
  ring.seal_commands();
  while (ring.try_close() != close_result::closed) {
  }
  std::printf("%s FILE transfers passed: %s %s, liburing=%d.%d\n",
              started->development ? "development" : "pinned",
              started->kernel.release, started->kernel.version,
              started->liburing_major, started->liburing_minor);
} catch (std::exception const &error) {
  std::fprintf(stderr, "FILE test failed: %s\n", error.what());
  return 1;
}
