#include <sched-flow/runtime.hpp>

#include <algorithm>
#include <charconv>
#include <fcntl.h>
#include <limits>
#include <linux/perf_event.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <unistd.h>

namespace sched_flow {
namespace {
enum index : std::uint8_t {
  flags,
  faults,
  reclaim,
  compact,
  cache,
  traffic,
  mapped,
  resident,
  minor,
  major,
  cycles,
  cycles_enabled,
  cycles_running,
  cache_enabled,
  cache_running,
  llc,
  llc_enabled,
  llc_running
};

struct perf_selector {
  std::uint32_t type;
  std::uint64_t id;
};

struct counter_fields {
  index raw;
  index enabled;
  index running;
};
constexpr counter_fields cycle_fields{cycles, cycles_enabled, cycles_running};
constexpr counter_fields cache_fields{cache, cache_enabled, cache_running};
constexpr counter_fields llc_fields{llc, llc_enabled, llc_running};

int perf_counter(perf_selector selector) noexcept {
  perf_event_attr attr{};

  attr.type = selector.type;
  attr.size = sizeof(attr);
  attr.config = selector.id;
  attr.exclude_kernel = 1;
  attr.exclude_hv = 1;
  attr.read_format =
      PERF_FORMAT_TOTAL_TIME_ENABLED | PERF_FORMAT_TOTAL_TIME_RUNNING;
  return static_cast<int>(
      ::syscall(SYS_perf_event_open, &attr, 0, -1, -1, PERF_FLAG_FD_CLOEXEC));
}

auto read_counter(int fd) noexcept -> std::optional<runtime_pmu_count> {
  if (fd < 0)
    return {};

  std::array<std::uint64_t, 3> values;
  if (::read(fd, values.data(), sizeof(values)) != sizeof(values) ||
      values[2] > values[1] ||
      values[1] >
          static_cast<std::uint64_t>(std::chrono::nanoseconds::max().count()))
    return {};

  return runtime_pmu_count{values[0],
                           {std::chrono::nanoseconds{values[1]},
                            std::chrono::nanoseconds{values[2]}}};
}

struct vmstat {
  std::optional<std::uint64_t> reclaim_stalls;
  std::optional<std::uint64_t> compaction_stalls;
};

auto read_vmstat() noexcept -> vmstat {
  const auto fd = ::open("/proc/vmstat", O_RDONLY | O_CLOEXEC);
  if (fd < 0)
    return {};

  std::array<char, 16'384> bytes;

  std::size_t used = 0;

  bool complete = false;

  for (unsigned attempt = 0; attempt != 16 && used != bytes.size(); ++attempt) {
    const auto count = ::read(fd, bytes.data() + used, bytes.size() - used);
    if (count <= 0) {
      complete = count == 0;
      break;
    }

    used += static_cast<std::size_t>(count);
  }

  static_cast<void>(::close(fd));

  if (!complete)
    return {};

  vmstat result;

  std::string_view lines{bytes.data(), used};

  bool valid_reclaim = true;

  while (!lines.empty()) {
    const auto end = lines.find('\n');
    if (end == std::string_view::npos)
      return {};

    const auto line = lines.substr(0, end);
    lines.remove_prefix(end + 1);

    const auto space = line.find(' ');

    const auto name = line.substr(0, space);
    if (space == std::string_view::npos ||
        (!name.starts_with("allocstall_") && name != "compact_stall"))
      continue;

    const auto number = line.substr(space + 1);

    std::uint64_t value{};

    const auto [last, error] =
        std::from_chars(number.data(), number.data() + number.size(), value);
    if (error != std::errc{} || last != number.data() + number.size())
      return {};

    if (name == "compact_stall") {
      result.compaction_stalls = value;
    } else {
      const auto prior = result.reclaim_stalls.value_or(0);
      if (value > std::numeric_limits<std::uint64_t>::max() - prior)
        valid_reclaim = false;
      else
        result.reclaim_stalls = prior + value;
    }
  }

  if (!valid_reclaim)
    result.reclaim_stalls.reset();

  return result;
}
} // namespace

auto runtime_pmu_scaling::scale(std::uint64_t raw) const noexcept
    -> std::optional<long double> {
  if (time_running.count() <= 0 || time_enabled < time_running)
    return {};

  return static_cast<long double>(raw) *
         (static_cast<long double>(time_enabled.count()) /
          static_cast<long double>(time_running.count()));
}

runtime_hardware_sampler::~runtime_hardware_sampler() {
  for (const auto fd : counters_) {
    if (fd >= 0)
      static_cast<void>(::close(fd));
  }
}

bool runtime_hardware_sampler::prepare(
    runtime_hardware_config config) noexcept {
  if (prepared_)
    return false;
  if (!config.mapping.empty()) {
    const auto page = ::sysconf(_SC_PAGESIZE);
    const auto base = reinterpret_cast<std::uintptr_t>(config.mapping.data());
    if (page <= 0 || base % static_cast<std::size_t>(page) ||
        config.mapping.size() % static_cast<std::size_t>(page) ||
        config.residency_scratch.size() <
            config.mapping.size() / static_cast<std::size_t>(page))
      return false;

    const auto pages = config.mapping.size() / static_cast<std::size_t>(page);

    const auto scratch =
        reinterpret_cast<std::uintptr_t>(config.residency_scratch.data());
    if (base <= scratch ? scratch - base < config.mapping.size()
                        : base - scratch < pages)
      return false;

    page_bytes_ = static_cast<std::size_t>(page);
  }
  config_ = config;
  if (config.sample_thread_pmu) {
    counters_[0] = perf_counter({PERF_TYPE_HARDWARE, PERF_COUNT_HW_CPU_CYCLES});
    counters_[1] =
        perf_counter({PERF_TYPE_HARDWARE, PERF_COUNT_HW_CACHE_MISSES});

    constexpr std::uint64_t llc_read_misses =
        std::uint64_t{PERF_COUNT_HW_CACHE_LL} |
        (std::uint64_t{PERF_COUNT_HW_CACHE_OP_READ} << 8U) |
        (std::uint64_t{PERF_COUNT_HW_CACHE_RESULT_MISS} << 16U);
    counters_[2] = perf_counter({PERF_TYPE_HW_CACHE, llc_read_misses});
    if (const auto line = ::sysconf(_SC_LEVEL3_CACHE_LINESIZE); line > 0)
      cache_line_bytes_ = static_cast<std::uint64_t>(line);
  }
  prepared_ = true;

  return true;
}

void runtime_hardware_sampler::collect() noexcept {
  if (!prepared_)
    return;

  detail::observation<18>::words sample{};
  const auto set = [&](index field, std::uint64_t value) {
    sample[field] = value;
    sample[flags] |= std::uint64_t{1} << field;
  };

  rusage usage{};
  if (::getrusage(RUSAGE_SELF, &usage) == 0 && usage.ru_minflt >= 0 &&
      usage.ru_majflt >= 0) {
    const auto soft = static_cast<std::uint64_t>(usage.ru_minflt);

    const auto hard = static_cast<std::uint64_t>(usage.ru_majflt);

    set(minor, soft);
    set(major, hard);
    set(faults, soft + hard);
  }
  if (!config_.mapping.empty()) {
    const auto pages = config_.mapping.size() / page_bytes_;

    auto scratch = config_.residency_scratch.first(pages);
    if (::mincore(const_cast<std::byte *>(config_.mapping.data()),
                  config_.mapping.size(), scratch.data()) == 0) {
      set(mapped, config_.mapping.size());

      const auto present = std::ranges::count_if(
          scratch, [](auto page) { return static_cast<unsigned>(page) & 1U; });
      set(resident, static_cast<std::uint64_t>(present) * page_bytes_);
    }
  }

  if (config_.sample_host_vmstat) {
    const auto stats = read_vmstat();

    if (stats.reclaim_stalls)
      set(reclaim, *stats.reclaim_stalls);

    if (stats.compaction_stalls)
      set(compact, *stats.compaction_stalls);
  }

  const auto sample_counter = [&](int fd, counter_fields fields) {
    const auto [raw, enabled, running] = fields;

    auto count = read_counter(fd);
    if (count) {
      set(raw, count->raw);
      set(enabled,
          static_cast<std::uint64_t>(count->timing.time_enabled.count()));
      set(running,
          static_cast<std::uint64_t>(count->timing.time_running.count()));
    }

    return count;
  };
  static_cast<void>(sample_counter(counters_[0], cycle_fields));
  static_cast<void>(sample_counter(counters_[1], cache_fields));

  const auto llc_count = sample_counter(counters_[2], llc_fields);
  if (llc_count && cache_line_bytes_) {
    const auto scaled = llc_count->timing.scale(llc_count->raw);
    if (scaled && *scaled * cache_line_bytes_ < 0x1p64L)
      set(traffic, static_cast<std::uint64_t>(*scaled * cache_line_bytes_));
  }

  published_.publish(sample);
}

auto runtime_hardware_sampler::latest() const noexcept
    -> runtime_hardware_metrics {
  const auto sample = published_.read();
  if (!sample)
    return {};

  const auto get = [&](index field) -> std::optional<std::uint64_t> {
    if (!((*sample)[flags] & (std::uint64_t{1} << field)))
      return {};

    return (*sample)[field];
  };
  const auto counter =
      [&](counter_fields fields) -> std::optional<runtime_pmu_count> {
    const auto [raw, enabled, running] = fields;

    const auto value = get(raw);
    if (!value)
      return {};

    return runtime_pmu_count{*value,
                             {std::chrono::nanoseconds{(*sample)[enabled]},
                              std::chrono::nanoseconds{(*sample)[running]}}};
  };
  const auto cycle_count = counter(cycle_fields);

  return {.page_faults = get(faults),
          .reclaim_events = get(reclaim),
          .compaction_events = get(compact),
          .cache_events = get(cache),
          .memory_traffic = get(traffic),
          .mapped_bytes = get(mapped),
          .resident_bytes = get(resident),
          .pmu_scaling =
              cycle_count ? std::optional{cycle_count->timing} : std::nullopt,
          .minor_page_faults = get(minor),
          .major_page_faults = get(major),
          .cpu_cycles = get(cycles),
          .cache_misses = counter(cache_fields),
          .last_level_read_misses = counter(llc_fields)};
}
} // namespace sched_flow
