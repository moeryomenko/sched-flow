#include "platform.hpp"

#include <sched-flow/cpu.hpp>

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <latch>
#include <limits>
#include <semaphore>
#include <source_location>
#include <string_view>
#include <thread>

#if defined(__linux__) && defined(__x86_64__)
#include <sched.h>
#include <sys/mman.h>
#include <unistd.h>
#include <xmmintrin.h>
#endif

namespace {
namespace cpu = sched_flow::cpu;
namespace ex = sched_flow::execution;
namespace memory = sched_flow::memory;

void check(bool value,
           std::source_location where = std::source_location::current()) {
  if (!value) {
    std::fprintf(stderr, "check failed at line %u\n", where.line());
    std::abort();
  }
}

void policy() {
  using namespace cpu::kernels;
  using enum cpu::vector_isa;
  constexpr auto basic_avx = (1U << 26U) | (1U << 27U) | (1U << 28U);
  constexpr auto basic_fma = basic_avx | (1U << 12U);
  constexpr auto extended = (1U << 5U) | (1U << 16U);
  check(!supported(decode(basic_avx ^ (1U << 27U), extended, 0xe6), avx2));
  check(!supported(decode(basic_avx, extended, 0x02), avx2));
  check(supported(decode(basic_avx, extended, 0x06), avx2));
  check(!supported(decode(basic_avx, extended, 0xe6), avx2_fma));
  check(supported(decode(basic_fma, extended, 0x06), avx2_fma));
  check(!supported(decode(basic_fma, extended, 0x66), avx512f));
  check(!supported(decode(basic_avx, extended, 0xe6), avx512f));
  check(supported(decode(basic_fma, extended, 0xe6), avx512f));
  check(!supported(capabilities{false, true, true}, avx512f));
  auto const mixed = intersect(decode(basic_fma, extended, 0xe6),
                               decode(basic_avx, extended, 0x06));
  check(supported(mixed, avx2) && !supported(mixed, avx2_fma) &&
        !supported(mixed, avx512f));

  ex::fixed_thread_pool pool{1, 2};
  auto handle = cpu::register_kernel(pool.get_vector_scheduler(), {});
  check(!handle && handle.error() == cpu::kernel_error::unsupported);
  auto invalid =
      cpu::register_kernel(pool.get_vector_scheduler(), {.isa = avx2_fma});
  check(!invalid && invalid.error() == cpu::kernel_error::invalid_manifest);
  invalid = cpu::register_kernel(pool.get_vector_scheduler(),
                                 {.kind = cpu::kernel_kind::probe_u32});
  check(!invalid && invalid.error() == cpu::kernel_error::invalid_manifest);
}

enum class signal { none, value, stopped, other_error, busy };
struct observation {
  std::binary_semaphore done{0};
  std::binary_semaphore *release{};
  std::latch *left{};
  signal result{};
  cpu::dispatch_error error{};
  int cpu{-1};
  unsigned mxcsr{};
};

struct receiver {
  using receiver_concept = ex::receiver_t;
  observation *out;
  sched_flow::inplace_stop_source *source{};
  unsigned *polls{};

  struct scripted_token {
    sched_flow::inplace_stop_source *source;
    unsigned *polls;

    template <class Callback>
    using callback_type = sched_flow::inplace_stop_callback<Callback>;

    bool stop_possible() const noexcept { return source != nullptr; }
    bool stop_requested() const noexcept {
      // Start; first admission, entry and exit; second admission and entry.
      // Stop after the second commit but before the next probe step.
      if (polls != nullptr && ++*polls == 6)
        check(source->request_stop());
      return source && source->stop_requested();
    }
    bool operator==(const scripted_token &) const noexcept = default;
  };

  struct env {
    scripted_token token;
    auto query(sched_flow::get_stop_token_t) const noexcept { return token; }
  };
  auto get_env() const noexcept { return env{{source, polls}}; }

  void set_value() && noexcept { complete(signal::value); }
  void set_stopped() && noexcept { complete(signal::stopped); }
  void set_error(cpu::dispatch_error error) && noexcept {
    out->error = error;
    complete(error == cpu::dispatch_error::busy ? signal::busy
                                                : signal::other_error);
  }
  void complete(signal result) const noexcept {
    auto *release = out->release;
    auto *left = out->left;
    out->result = result;
#if defined(__linux__) && defined(__x86_64__)
    out->cpu = sched_getcpu();
    out->mxcsr = _mm_getcsr();
#endif
    out->done.release();
    if (release != nullptr && result == signal::value) {
      release->acquire();
      left->count_down();
    }
  }
};

struct fallback_receiver : receiver {
  void set_error(ex::fixed_pool_error error) && noexcept {
    check(error == ex::fixed_pool_error::busy);
    complete(signal::busy);
  }
};

void explicit_task_fallback() {
  ex::fixed_thread_pool pool{1, 2};
  auto const ts = pool.get_scheduler();
  unsigned value{};
  for (;;) {
    observation result;
    auto scalar = ex::then(ex::schedule(ts), [&]() noexcept { value = 42; });
    auto operation =
        ex::connect(std::move(scalar), fallback_receiver{{&result}});
    ex::start(operation);
    result.done.acquire();
    if (result.result == signal::busy)
      continue;
    check(result.result == signal::value && value == 42);
    break;
  }
}

#if defined(__linux__) && defined(__x86_64__)
memory::lease retain(memory::unit_slot &slot, memory::root_account &root,
                     std::span<std::byte> bytes, std::size_t alignment = 4) {
  memory::reserve_request request{&slot, bytes, bytes.size(), alignment};
  memory::reservation reserved;
  check(root.try_reserve(std::span(&request, 1), std::span(&reserved, 1))
            .has_value());
  return reserved.materialize();
}

memory::const_buffer_lease read_slice(memory::lease const &parent,
                                      std::size_t offset, std::size_t bytes) {
  auto slice = memory::const_buffer_lease::slice(parent, offset, bytes);
  check(slice.has_value());
  return std::move(*slice);
}

void run(cpu::vector_scheduler scheduler, cpu::kernel_handle kernel,
         cpu::kernel_bindings const &bindings, observation &out,
         cpu::dispatch_options options = {},
         sched_flow::inplace_stop_source *stop = nullptr,
         unsigned *polls = nullptr) {
  do {
    auto sender = cpu::dispatch(scheduler, kernel, bindings, options);
    check(ex::get_completion_scheduler<ex::set_value_t>(ex::get_env(sender)) ==
          scheduler);
    auto operation = ex::connect(sender, receiver{&out, stop, polls});
    ex::start(operation);
    out.done.acquire();
    if (out.result == signal::busy) {
      check(polls == nullptr || *polls == 1);
      if (polls != nullptr)
        *polls = 0;
      std::this_thread::yield();
    }
  } while (out.result == signal::busy);
}

void guard_and_numeric(ex::fixed_thread_pool &pool, cpu::kernel_handle avx2,
                       unsigned worker_mxcsr) {
  auto const page_size = static_cast<std::size_t>(sysconf(_SC_PAGESIZE));
  constexpr auto length = 4105U;
  auto const readable =
      ((length * sizeof(float) + page_size - 1) / page_size) * page_size;
  auto const mapped = readable + page_size;
  auto *mapping = mmap(nullptr, mapped, PROT_READ | PROT_WRITE,
                       MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  check(mapping != MAP_FAILED);
  auto *bytes = static_cast<std::byte *>(mapping);
  check(mprotect(bytes + readable, page_size, PROT_NONE) == 0);
  auto *elements = reinterpret_cast<float *>(bytes + readable) - length;
  std::ranges::fill_n(elements, length, 1.0F + 0x1p-23F);
  alignas(64) std::array<float, length + 2> output;
  output.fill(55.0F);
  {
    memory::root_account root;
    check(root.configure(2 * mapped, 1, 2).has_value());
    memory::unit_slot source(root), sink(root);
    auto parent = retain(source, root, {bytes, mapped});
    auto destination =
        retain(sink, root, std::as_writable_bytes(std::span(output)));
    auto input = read_slice(parent, readable - length * sizeof(float),
                            length * sizeof(float));
    auto tail = destination.slice(sizeof(float), length * sizeof(float),
                                  memory::access_mode::read_write);
    check(tail.has_value());
    cpu::kernel_bindings const bindings{input, *tail};
    observation result;
    auto scheduler = pool.get_vector_scheduler();
    run(scheduler, avx2, bindings, result, {1.0F - 0x1p-23F, -1.0F});
    check(result.result == signal::value && result.mxcsr == worker_mxcsr);
    check(std::ranges::all_of(std::span(output).subspan(1, length),
                              [](float x) { return x == 0.0F; }));
    check(output.front() == 55.0F && output.back() == 55.0F);
    std::puts("native AVX2 split: guarded exact slice, tail and MXCSR");

    auto fma = cpu::register_kernel(scheduler,
                                    {.isa = cpu::vector_isa::avx2_fma,
                                     .numerical = cpu::numerical_mode::fused});
    if (fma) {
      run(scheduler, *fma, bindings, result, {1.0F - 0x1p-23F, -1.0F});
      check(result.result == signal::value && result.mxcsr == worker_mxcsr);
      check(std::ranges::all_of(std::span(output).subspan(1, length),
                                [](float x) { return x == -0x1p-46F; }));
      std::puts("native AVX2/FMA: fused result differs from split");
    }
    auto wide =
        cpu::register_kernel(scheduler, {.isa = cpu::vector_isa::avx512f});
    if (wide) {
      run(scheduler, *wide, bindings, result, {1.0F - 0x1p-23F, -1.0F});
      check(result.result == signal::value && result.mxcsr == worker_mxcsr);
      check(std::ranges::all_of(std::span(output).subspan(1, length),
                                [](float x) { return x == 0.0F; }));
      std::puts("native AVX-512F split: guarded exact slice and tail");
    }

    // The executing thread inherited flush-to-zero and DAZ. The kernel does
    // not inherit either, and must restore both before unrelated receiver work.
    elements[0] = std::numeric_limits<float>::denorm_min();
    run(scheduler, avx2, bindings, result, {2.0F, 0.0F});
    check(result.result == signal::value && result.mxcsr == worker_mxcsr);
    check(output[1] == 2.0F * std::numeric_limits<float>::denorm_min());

    auto overlapping =
        read_slice(destination, sizeof(float), length * sizeof(float));
    run(scheduler, avx2, {overlapping, *tail}, result);
    check(result.result == signal::other_error &&
          result.error == cpu::dispatch_error::invalid_bindings);
    auto misaligned = read_slice(parent, readable - length * sizeof(float) - 1,
                                 length * sizeof(float));
    run(scheduler, avx2, {misaligned, *tail}, result);
    check(result.result == signal::other_error &&
          result.error == cpu::dispatch_error::invalid_bindings);
    ex::fixed_thread_pool other{1, 2};
    run(other.get_vector_scheduler(), avx2, bindings, result);
    check(result.result == signal::other_error &&
          result.error == cpu::dispatch_error::wrong_pool);
  }
  check(munmap(mapping, mapped) == 0);
}

void probes(cpu::vector_scheduler scheduler) {
  constexpr auto terminal = std::numeric_limits<std::uint32_t>::max();
  auto const page_size = static_cast<std::size_t>(sysconf(_SC_PAGESIZE));
  auto *mapping = mmap(nullptr, 2 * page_size, PROT_READ | PROT_WRITE,
                       MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  check(mapping != MAP_FAILED);
  auto *bytes = static_cast<std::byte *>(mapping);
  check(mprotect(bytes + page_size, page_size, PROT_NONE) == 0);
  constexpr std::array next{1U, 2U, 0U, 4U};
  auto *table_bytes = bytes + page_size - sizeof(next);
  std::memcpy(table_bytes, next.data(), sizeof(next));
  std::array<std::uint32_t, 11> starts{0, 1, 2, 3, 4, terminal, 1, 0, 2, 3, 1};
  std::array<std::uint32_t, 11> output;
  constexpr std::array expected{1U, 2U, 0U, terminal, terminal, terminal,
                                2U, 1U, 0U, terminal, 2U};
  memory::root_account root;
  check(root.configure(512, 1, 3).has_value());
  memory::unit_slot next_slot(root), starts_slot(root), output_slot(root);
  {
    auto table = retain(next_slot, root, {table_bytes, sizeof(next)});
    auto from =
        retain(starts_slot, root, std::as_writable_bytes(std::span(starts)));
    auto to =
        retain(output_slot, root, std::as_writable_bytes(std::span(output)));
    cpu::kernel_bindings const bindings{
        read_slice(table, 0, table.bytes().size()), to,
        read_slice(from, 0, from.bytes().size())};
    for (bool prefetch : {false, true}) {
      auto kernel =
          cpu::register_kernel(scheduler, {.kind = cpu::kernel_kind::probe_u32,
                                           .probe_hops = 7,
                                           .probe_rounds_per_segment = 2,
                                           .prefetch_next = prefetch});
      check(kernel.has_value());
      observation result;
      output.fill(99);
      run(scheduler, *kernel, bindings, result);
      check(result.result == signal::value && output == expected);
      output.fill(99);
      sched_flow::inplace_stop_source source;
      unsigned polls{};
      run(scheduler, *kernel, bindings, result, {}, &source, &polls);
      check(result.result == signal::stopped && polls == 6);
      check(
          std::ranges::all_of(output, [](auto index) { return index == 99; }));
    }
  }
  check(munmap(mapping, 2 * page_size) == 0);
  std::puts(
      "native AMAC: guarded masked gathers, demand/prefetch, yields and stop");
}

void streaming(cpu::vector_scheduler scheduler, bool two_issuers) {
  constexpr std::size_t elements = 8192;
  alignas(64) std::array<float, elements> input;
  alignas(64) std::array<float, 2 * elements> output;
  input.fill(2.0F);
  output.fill(55.0F);
  memory::root_account root;
  check(root.configure(sizeof(input) + sizeof(output), 1, 2).has_value());
  memory::unit_slot source(root), sink(root);
  auto from =
      retain(source, root, std::as_writable_bytes(std::span(input)), 64);
  auto to = retain(sink, root, std::as_writable_bytes(std::span(output)), 64);
  auto read = read_slice(from, 0, from.bytes().size());

  auto const variant = [&](cpu::vector_isa isa, cpu::numerical_mode mode) {
    auto kernel = cpu::register_kernel(
        scheduler,
        {.isa = isa, .numerical = mode, .stores = cpu::store_mode::streaming});
    if (!kernel)
      return;
    auto first =
        to.slice(0, elements * sizeof(float), memory::access_mode::read_write);
    auto second = to.slice(elements * sizeof(float), elements * sizeof(float),
                           memory::access_mode::read_write);
    check(first.has_value() && second.has_value());
    auto misaligned = to.slice(sizeof(float), elements * sizeof(float),
                               memory::access_mode::read_write);
    check(misaligned.has_value());
    observation a, b;
    run(scheduler, *kernel, {read, *misaligned}, a);
    check(a.result == signal::other_error &&
          a.error == cpu::dispatch_error::invalid_bindings);
    std::binary_semaphore permit{0};
    std::latch left{1};
    a.release = two_issuers ? &permit : nullptr;
    a.left = &left;
    output.fill(55.0F);
    run(scheduler, *kernel, {read, *first}, a, {2.0F, 1.0F});
    check(a.result == signal::value && a.cpu >= 0);
    check(std::ranges::all_of(std::span(output).first(elements),
                              [](float x) { return x == 5.0F; }));
    run(scheduler, *kernel, {read, *second}, b, {2.0F, 2.0F});
    check(b.result == signal::value && b.cpu >= 0);
    check(std::ranges::all_of(std::span(output).last(elements),
                              [](float x) { return x == 6.0F; }));
    if (two_issuers) {
      check(a.cpu != b.cpu);
      permit.release();
      left.wait();
    }
    std::printf("native streaming ISA=%u, issuer CPUs %d and %d\n",
                static_cast<unsigned>(isa), a.cpu, b.cpu);
  };
  variant(cpu::vector_isa::avx2, cpu::numerical_mode::split);
  variant(cpu::vector_isa::avx2_fma, cpu::numerical_mode::fused);
  variant(cpu::vector_isa::avx512f, cpu::numerical_mode::split);
}
#endif
} // namespace

int main(int argc, char **argv) {
  check(argc == 2);
  if (std::string_view(argv[1]) == "policy") {
    policy();
    explicit_task_fallback();
    return 0;
  }
#if defined(__linux__) && defined(__x86_64__)
  if (!cpu::kernels::distinct_cpus(1).empty()) {
    unsigned previous = _mm_getcsr();
    auto const worker_mxcsr = previous | 0xe040U;
    _mm_setcsr(worker_mxcsr);
    auto const two_issuers = !cpu::kernels::distinct_cpus(2).empty();
    ex::fixed_thread_pool pool{two_issuers ? 2U : 1U, 4,
                               ex::fixed_pool_placement::pinned_vector};
    _mm_setcsr(previous);
    auto scheduler = pool.get_vector_scheduler();
    auto avx2 = cpu::register_kernel(scheduler, {});
    if (avx2) {
      guard_and_numeric(pool, *avx2, worker_mxcsr);
      probes(scheduler);
      streaming(scheduler, two_issuers);
      return 0;
    }
  }
#endif
  std::puts("native AVX2 placement unavailable; no ISA object executed");
  return 77;
}
