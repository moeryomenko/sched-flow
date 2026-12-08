#include "../perf-events.hpp"
#include "storage_scratch.hpp"

#include <liburing.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <memory>
#include <numeric>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <sys/uio.h>
#include <time.h>
#include <unistd.h>
#include <vector>

namespace {
using clock_type = std::chrono::steady_clock;
using ns = std::chrono::nanoseconds;

using storage_fixture::unsupported;

void require(bool valid, char const *reason) {
  if (!valid)
    throw std::runtime_error(reason);
}

template <typename Execute> auto while_requests_may_be_live(Execute execute) {
  try {
    return execute();
  } catch (unsupported const &error) {
    std::cerr << "storage: " << error.what() << '\n';

    std::_Exit(77);
  } catch (std::exception const &error) {
    // Ring teardown can outlive close. Preserve process-owned buffers
    // until the isolated process exits when completion is unproven.
    std::cerr << "storage: " << error.what() << '\n';

    std::_Exit(1);
  }
}

struct file {
  explicit file(int fd) noexcept : fd(fd) {}
  file(file const &) = delete;
  file &operator=(file const &) = delete;
  ~file() {
    if (fd >= 0)
      ::close(fd);
  }
  int fd;
};

struct ring {
  explicit ring(unsigned depth, unsigned flags) {
    io_uring_params options{};

    options.flags = flags;

    const auto rc = io_uring_queue_init_params(depth, &value, &options);
    if (rc == -EPERM || rc == -EACCES || rc == -ENOSYS || rc == -EOPNOTSUPP ||
        (flags && rc == -EINVAL))
      throw unsupported("requested io_uring setup unavailable: " +
                        std::to_string(-rc));
    require(rc == 0, "io_uring setup failed");
  }
  ring(ring const &) = delete;
  ring &operator=(ring const &) = delete;
  ~ring() { io_uring_queue_exit(&value); }
  io_uring value{};
};

auto number(std::string_view text) -> unsigned {
  unsigned value{};
  const auto [end, error] =
      std::from_chars(text.data(), text.data() + text.size(), value);
  require(error == std::errc{} && end == text.data() + text.size(),
          "invalid integer");

  return value;
}

auto payload(unsigned index, bool writing) -> std::byte {
  return static_cast<std::byte>((index * 37U + (writing ? 193U : 51U)) % 251U);
}

auto marker(unsigned index, bool writing) -> std::uint32_t {
  return std::uint32_t{index} | (writing ? 0x80000000U : 0U);
}

void prepare(std::byte *bytes, unsigned size, unsigned index, bool writing) {
  const auto tag = marker(index, writing);
  std::memcpy(bytes, &tag, sizeof(tag));
  std::fill(bytes + sizeof(tag), bytes + size, payload(index, writing));
}

bool matches(std::byte const *bytes, unsigned size, unsigned index,
             bool writing) {
  std::uint32_t tag{};
  std::memcpy(&tag, bytes, sizeof(tag));

  return tag == marker(index, writing) &&
         std::all_of(bytes + sizeof(tag), bytes + size, [=](std::byte value) {
           return value == payload(index, writing);
         });
}

auto elapsed(clock_type::time_point begin) -> ns::rep {
  return std::chrono::duration_cast<ns>(clock_type::now() - begin).count();
}

auto thread_cpu_ns() -> ns::rep {
  timespec stamp{};
  require(::clock_gettime(CLOCK_THREAD_CPUTIME_ID, &stamp) == 0,
          "thread CPU clock unavailable");
  return std::chrono::duration_cast<ns>(std::chrono::seconds(stamp.tv_sec))
             .count() +
         stamp.tv_nsec;
}

enum class mix { read, write, mixed };

struct settings {
  unsigned block, depth, operations, seed;
  bool direct, random;
  mix direction;
  unsigned ring_flags{};
  unsigned completion_batch{1};
  bool fixed_files{};
  bool fixed_buffers{};
  bool phase_counters{};
  bool cancel_probe{};

  bool writes(unsigned index) const noexcept {
    return direction == mix::write || (direction == mix::mixed && index % 2);
  }
};

void check_registration(int result, char const *what) {
  if (result == -EPERM || result == -EACCES || result == -EOPNOTSUPP ||
      result == -EINVAL || result == -ENOMEM)
    throw unsupported(std::string(what) +
                      " unavailable: " + std::to_string(-result));
  require(result == 0, what);
}

struct cancellation_result {
  int target_result{};
  int request_result{};
  ns::rep target_observed_ns{};
  ns::rep request_observed_ns{};
};

auto cancel_read(io_uring &queue, int fd, std::byte *bytes, settings options)
    -> cancellation_result {
  constexpr std::uint64_t target = 0, request = 1;

  auto *entry = io_uring_get_sqe(&queue);

  require(entry, "no SQE for cancellation target");
  if (options.fixed_buffers)
    io_uring_prep_read_fixed(entry, fd, bytes, options.block, 0, 0);
  else
    io_uring_prep_read(entry, fd, bytes, options.block, 0);
  if (options.fixed_files)
    entry->flags |= IOSQE_FIXED_FILE;
  io_uring_sqe_set_data64(entry, target);

  require(io_uring_submit(&queue) == 1,
          "cancellation target submission failed");

  entry = io_uring_get_sqe(&queue);
  require(entry, "no SQE for cancellation request");
  io_uring_prep_cancel64(entry, target, 0);
  io_uring_sqe_set_data64(entry, request);

  const auto started = clock_type::now();

  require(io_uring_submit(&queue) == 1,
          "cancellation request submission failed");

  std::array<int, 2> results{};

  std::array<ns::rep, 2> observed{};

  std::array<bool, 2> seen{};

  for (int i = 0; i != 2; ++i) {
    io_uring_cqe *completion{};

    __kernel_timespec limit{5, 0};
    require(io_uring_wait_cqe_timeout(&queue, &completion, &limit) == 0,
            "cancellation completion wait failed");
    const auto id = io_uring_cqe_get_data64(completion);
    require(id < seen.size() && !seen[id], "unexpected cancellation CQE");
    seen[id] = true;
    observed[id] = elapsed(started);
    results[id] = completion->res;
    io_uring_cqe_seen(&queue, completion);
  }

  const auto cancel = results[request];
  if (cancel == 0) {
    require(results[target] == -ECANCELED || results[target] == -EINTR,
            "successful cancel did not cancel its target");
  } else {
    require(cancel == -ENOENT || cancel == -EALREADY || cancel == -EINVAL ||
                cancel == -EOPNOTSUPP,
            "unexpected cancellation result");
    require(results[target] == static_cast<int>(options.block) &&
                matches(bytes, options.block, 0, options.writes(0)),
            "uncanceled target did not complete with expected data");
  }
  return {results[target], cancel, observed[target], observed[request]};
}

auto profile(char const *directory, settings options) -> int {
  const storage_fixture::scratch_directory scratch(directory);
  const file data(scratch.anonymous_file(options.direct));

  void *allocation{};

  const auto buffer_bytes = std::size_t{options.block} * options.depth;
  require(::posix_memalign(&allocation, 4096, buffer_bytes) == 0,
          "cannot allocate aligned I/O buffers");
  const std::unique_ptr<void, decltype(&std::free)> buffer(allocation,
                                                           &std::free);
  auto *bytes = static_cast<std::byte *>(buffer.get());

  ring queue(options.depth, options.ring_flags);

  if (options.fixed_files)
    check_registration(io_uring_register_files(&queue.value, &data.fd, 1),
                       "fixed file registration");

  if (options.fixed_buffers) {
    std::vector<iovec> regions(options.depth);
    for (unsigned slot = 0; slot != options.depth; ++slot)
      regions[slot] = {bytes + std::size_t{slot} * options.block,
                       options.block};

    check_registration(
        io_uring_register_buffers(&queue.value, regions.data(), options.depth),
        "fixed buffer registration");
  }
  for (unsigned index = 0; index != options.operations; ++index) {
    prepare(bytes, options.block, index, false);
    const auto offset = static_cast<off_t>(index) * options.block;
    const auto issued = ::pwrite(data.fd, bytes, options.block, offset);
    if (options.direct && issued < 0 && errno == EINVAL)
      throw unsupported("direct I/O alignment rejected");
    require(issued == options.block, "scratch initialization failed");
  }
  require(::fsync(data.fd) == 0, "scratch initialization flush failed");

  std::vector<unsigned> order(options.operations);
  std::iota(order.begin(), order.end(), 0U);

  if (options.random) {
    auto state = options.seed;
    for (auto count = order.size(); count > 1; --count) {
      state = state * 1664525U + 1013904223U;
      std::swap(order[count - 1], order[state % count]);
    }
  }

  std::uint64_t order_hash = 14695981039346656037ULL;
  for (const auto index : order)
    order_hash = (order_hash ^ index) * 1099511628211ULL;

  std::vector<bool> seen(options.depth);
  std::vector<io_uring_cqe *> completions(options.completion_batch);

  std::optional<benchmark_perf::thread_capture> counters;
  if (options.phase_counters) {
    counters.emplace();
    counters->open();
  }

  unsigned submit_calls{}, cq_ready_peak{}, sq_ready_peak{},
      completion_batches{};

  ns::rep max_cqe_observed_ns{};

  ns::rep measured_ns{}, measured_cpu_ns{};

  unsigned reads{}, writes{};
  for (unsigned base = 0; base < options.operations; base += options.depth) {
    const auto count = std::min(options.depth, options.operations - base);
    for (unsigned slot = 0; slot != count; ++slot) {
      const auto index = order[base + slot];

      auto *storage = bytes + static_cast<std::size_t>(slot) * options.block;
      if (options.writes(index))
        prepare(storage, options.block, index, true);
    }

    std::fill(seen.begin(), seen.end(), false);

    if (counters)
      counters->start();

    const auto cpu_start = thread_cpu_ns();

    const auto submit = clock_type::now();
    for (unsigned slot = 0; slot != count; ++slot) {
      auto *entry = io_uring_get_sqe(&queue.value);
      require(entry, "unexpected SQ exhaustion");

      const auto index = order[base + slot];
      const auto offset = static_cast<std::uint64_t>(index) * options.block;
      auto *storage = bytes + static_cast<std::size_t>(slot) * options.block;
      const auto fd = options.fixed_files ? 0 : data.fd;

      if (options.writes(index)) {
        if (options.fixed_buffers)
          io_uring_prep_write_fixed(entry, fd, storage, options.block, offset,
                                    slot);
        else
          io_uring_prep_write(entry, fd, storage, options.block, offset);

        ++writes;
      } else {
        if (options.fixed_buffers)
          io_uring_prep_read_fixed(entry, fd, storage, options.block, offset,
                                   slot);
        else
          io_uring_prep_read(entry, fd, storage, options.block, offset);

        ++reads;
      }
      if (options.fixed_files)
        entry->flags |= IOSQE_FIXED_FILE;
      io_uring_sqe_set_data64(entry, slot);
    }
    ++submit_calls;
    sq_ready_peak = std::max(sq_ready_peak, io_uring_sq_ready(&queue.value));
    while_requests_may_be_live([&] {
      require(io_uring_submit(&queue.value) == static_cast<int>(count),
              "io_uring submission incomplete");
      for (unsigned completed = 0; completed != count;) {
        io_uring_cqe *entry{};
        require(io_uring_wait_cqe(&queue.value, &entry) == 0,
                "completion wait failed");
        cq_ready_peak =
            std::max(cq_ready_peak, io_uring_cq_ready(&queue.value));
        max_cqe_observed_ns = std::max(max_cqe_observed_ns, elapsed(submit));

        const auto batch = io_uring_peek_batch_cqe(
            &queue.value, completions.data(), options.completion_batch);
        require(batch != 0 && batch <= count - completed,
                "unexpected completion batch size");
        for (unsigned index = 0; index != batch; ++index) {
          auto const *completion = completions[index];
          const auto slot = io_uring_cqe_get_data64(completion);
          if (options.ring_flags == IORING_SETUP_IOPOLL &&
              (completion->res == -EOPNOTSUPP || completion->res == -EINVAL))
            throw unsupported("filesystem or device rejected polled I/O: " +
                              std::to_string(-completion->res));
          require(slot < count && !seen[slot] &&
                      completion->res == static_cast<int>(options.block),
                  "unexpected or short completion");
          seen[slot] = true;
        }
        io_uring_cq_advance(&queue.value, batch);
        completed += batch;
        ++completion_batches;
      }
    });
    measured_ns += elapsed(submit);
    measured_cpu_ns += thread_cpu_ns() - cpu_start;

    if (counters)
      counters->stop();

    for (unsigned slot = 0; slot != count; ++slot) {
      const auto index = order[base + slot];
      if (options.writes(index))
        continue;

      auto *storage = bytes + static_cast<std::size_t>(slot) * options.block;
      require(matches(storage, options.block, index, false),
              "read data mismatch");
    }
  }
  if (writes)
    require(::fsync(data.fd) == 0, "final verification flush failed");

  for (unsigned index = 0; index != options.operations; ++index) {
    const auto offset = static_cast<off_t>(index) * options.block;
    const bool changed = options.writes(index);
    require(::pread(data.fd, bytes, options.block, offset) == options.block &&
                matches(bytes, options.block, index, changed),
            "verified final file contents mismatch");
  }

  std::optional<cancellation_result> cancellation;
  if (options.cancel_probe)
    cancellation = while_requests_may_be_live([&] {
      return cancel_read(queue.value, options.fixed_files ? 0 : data.fd, bytes,
                         options);
    });

  require(measured_ns > 0, "I/O interval was below clock resolution");

  const auto completed_bytes =
      std::uint64_t{options.operations} * options.block;
  std::cout
      << "{\"schema_version\":1,\"backend\":\"raw-liburing\",\"device\":\""
      << scratch.device() << "\",\"completed_reads\":" << reads
      << ",\"completed_writes\":" << writes
      << ",\"completed_bytes\":" << completed_bytes
      << ",\"wall_ns\":" << measured_ns << ",\"submit_calls\":" << submit_calls
      << ",\"submit_reap_thread_cpu_ns\":" << measured_cpu_ns
      << ",\"block_bytes\":" << options.block
      << ",\"queue_depth\":" << options.depth << ",\"seed\":" << options.seed
      << ",\"order_hash_u64\":" << order_hash
      << ",\"completion_batch_limit\":" << options.completion_batch
      << ",\"completion_batches\":" << completion_batches
      << ",\"sampled_sq_ready_peak\":" << sq_ready_peak
      << ",\"sampled_cq_ready_peak\":" << cq_ready_peak
      << ",\"max_submit_to_cqe_observed_ns\":" << max_cqe_observed_ns
      << ",\"iops\":" << options.operations * 1e9 / measured_ns
      << ",\"bytes_per_second\":" << completed_bytes * 1e9 / measured_ns
      << ",\"fixed_files\":" << std::boolalpha << options.fixed_files
      << ",\"fixed_buffers\":" << options.fixed_buffers
      << ",\"direct\":" << options.direct << ",\"random\":" << options.random
      << ",\"ring_mode\":\""
      << (options.ring_flags == IORING_SETUP_SQPOLL   ? "sqpoll"
          : options.ring_flags == IORING_SETUP_IOPOLL ? "iopoll"
                                                      : "ordinary")
      << '"' << ",\"ring_flags\":" << options.ring_flags;
  if (counters) {
    std::cout
        << ",\"phase_counters\":{\"schema_version\":1,\"scope\":"
           "\"storage-submit-reap-thread\",\"workload_exit\":0,\"wall_ns\":"
        << measured_ns << ",\"counters\":";
    counters->write(stdout);
    std::cout << '}';
  }
  if (cancellation) {
    const auto result = cancellation->request_result;
    std::cout << ",\"cancellation\":{\"status\":\""
              << (result == 0 ? "canceled"
                  : result == -ENOENT || result == -EALREADY
                      ? "completion-won-race"
                      : "unsupported")
              << "\",\"target_result\":" << cancellation->target_result
              << ",\"request_result\":" << result
              << ",\"cancel_submit_to_target_observed_ns\":"
              << cancellation->target_observed_ns
              << ",\"cancel_submit_to_request_observed_ns\":"
              << cancellation->request_observed_ns << '}';
  }
  std::cout << "}\n";

  return 0;
}
} // namespace

int main(int argc, char **argv) {
  try {
    require(
        argc >= 8,
        "usage: storage SCRATCH_DIR buffered|direct sequential|random "
        "read|write|mixed BLOCK_BYTES DEPTH OPERATIONS "
        "[--fixed-files] [--fixed-buffers] [--sqpoll|--iopoll] [--cq-batch N] "
        "[--phase-counters] [--cancel-probe] [--seed N]");

    const auto io = std::string_view(argv[2]);
    const auto access = std::string_view(argv[3]);
    const auto direction = std::string_view(argv[4]);

    require(io == "buffered" || io == "direct", "invalid I/O mode");

    require(access == "sequential" || access == "random",
            "invalid access order");

    require(direction == "read" || direction == "write" || direction == "mixed",
            "invalid I/O direction");
    settings options{
        number(argv[5]),
        number(argv[6]),
        number(argv[7]),
        29,
        io == "direct",
        access == "random",
        direction == "read"    ? mix::read
        : direction == "write" ? mix::write
                               : mix::mixed,
    };

    bool batch_set = false, seed_set = false;
    for (int i = 8; i < argc; ++i) {
      const auto option = std::string_view(argv[i]);
      if (option == "--fixed-files" && !options.fixed_files)
        options.fixed_files = true;
      else if (option == "--fixed-buffers" && !options.fixed_buffers)
        options.fixed_buffers = true;
      else if (option == "--phase-counters" && !options.phase_counters)
        options.phase_counters = true;
      else if (option == "--cancel-probe" && !options.cancel_probe)
        options.cancel_probe = true;
      else if (option == "--seed" && !seed_set && i + 1 < argc) {
        options.seed = number(argv[++i]);
        seed_set = true;
      } else if (option == "--sqpoll" && !options.ring_flags)
        options.ring_flags = IORING_SETUP_SQPOLL;
      else if (option == "--iopoll" && !options.ring_flags)
        options.ring_flags = IORING_SETUP_IOPOLL;
      else if (option == "--cq-batch" && !batch_set && i + 1 < argc) {
        options.completion_batch = number(argv[++i]);
        batch_set = true;
      } else {
        throw std::invalid_argument("invalid or duplicate storage option");
      }
    }
    require(options.ring_flags != IORING_SETUP_IOPOLL || options.direct,
            "IOPOLL requires direct I/O");
    require(!options.cancel_probe || options.ring_flags != IORING_SETUP_IOPOLL,
            "cancellation diagnostic requires a non-IOPOLL ring");
    require(!options.cancel_probe ||
                options.ring_flags != IORING_SETUP_SQPOLL || options.depth >= 2,
            "SQPOLL cancellation diagnostic requires depth of at least two");
    require((options.block == 4096 || options.block == 16384 ||
             options.block == 65536 || options.block == 1048576) &&
                options.depth >= 1 && options.depth <= 128 &&
                options.operations >= 1 && options.operations <= 65536 &&
                options.completion_batch >= 1 &&
                options.completion_batch <= options.depth &&
                std::uint64_t{options.block} * options.operations <=
                    (1ULL << 30),
            "unsupported block size, depth, or total extent");

    return profile(argv[1], options);
  } catch (unsupported const &error) {
    std::cerr << error.what() << '\n';
    return 77;
  } catch (std::exception const &error) {
    std::cerr << error.what() << '\n';
    return 1;
  }
}
