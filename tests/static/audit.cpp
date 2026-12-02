#include "audit.hpp"

#include <atomic>
#include <cerrno>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <dlfcn.h>
#include <malloc.h>
#include <new>
#include <pthread.h>
#include <thread>

namespace {
std::atomic<unsigned> allocations;
std::atomic<unsigned> deallocations;
std::atomic<unsigned> attempts;
std::atomic<unsigned> starts;
std::atomic<unsigned> joins;
std::atomic<unsigned> detaches;
std::atomic<unsigned> fail_attempt;
} // namespace

// GNU linker wrapping covers direct calls from the executable and the
// installed Sched-Flow archives. Placement operators do not acquire memory.
#define WRAP(Symbol, Result, Params, Args, Count)                              \
  extern "C" Result __real_##Symbol Params;                                    \
  extern "C" Result __wrap_##Symbol Params {                                   \
    ++(Count);                                                                 \
    return __real_##Symbol Args;                                               \
  }

WRAP(malloc, void *, (std::size_t n), (n), allocations)
WRAP(calloc, void *, (std::size_t n, std::size_t bytes), (n, bytes),
     allocations)
// Reallocation can retire the old allocation as well as acquire a new one.
WRAP(realloc, void *, (void *p, std::size_t n), (p, n), allocations)
WRAP(reallocarray, void *, (void *p, std::size_t n, std::size_t bytes),
     (p, n, bytes), allocations)
WRAP(aligned_alloc, void *, (std::size_t align, std::size_t n), (align, n),
     allocations)
WRAP(posix_memalign, int, (void **p, std::size_t align, std::size_t n),
     (p, align, n), allocations)
WRAP(memalign, void *, (std::size_t align, std::size_t n), (align, n),
     allocations)
WRAP(valloc, void *, (std::size_t n), (n), allocations)
WRAP(pvalloc, void *, (std::size_t n), (n), allocations)
WRAP(strdup, char *, (const char *s), (s), allocations)
WRAP(strndup, char *, (const char *s, std::size_t n), (s, n), allocations)
WRAP(free, void, (void *p), (p), deallocations)

#define WRAP_NEW(Scalar, Array, Params, Args)                                  \
  WRAP(Scalar, void *, Params, Args, allocations)                              \
  WRAP(Array, void *, Params, Args, allocations)
WRAP_NEW(_Znwm, _Znam, (std::size_t n), (n))
WRAP_NEW(_ZnwmRKSt9nothrow_t, _ZnamRKSt9nothrow_t,
         (std::size_t n, const std::nothrow_t &tag), (n, tag))
WRAP_NEW(_ZnwmSt11align_val_t, _ZnamSt11align_val_t,
         (std::size_t n, std::align_val_t a), (n, a))
WRAP_NEW(_ZnwmSt11align_val_tRKSt9nothrow_t, _ZnamSt11align_val_tRKSt9nothrow_t,
         (std::size_t n, std::align_val_t a, const std::nothrow_t &tag),
         (n, a, tag))
#undef WRAP_NEW

#define WRAP_DELETE(Scalar, Array, Params, Args)                               \
  WRAP(Scalar, void, Params, Args, deallocations)                              \
  WRAP(Array, void, Params, Args, deallocations)
WRAP_DELETE(_ZdlPv, _ZdaPv, (void *p), (p))
WRAP_DELETE(_ZdlPvm, _ZdaPvm, (void *p, std::size_t n), (p, n))
WRAP_DELETE(_ZdlPvRKSt9nothrow_t, _ZdaPvRKSt9nothrow_t,
            (void *p, const std::nothrow_t &tag), (p, tag))
WRAP_DELETE(_ZdlPvSt11align_val_t, _ZdaPvSt11align_val_t,
            (void *p, std::align_val_t a), (p, a))
WRAP_DELETE(_ZdlPvmSt11align_val_t, _ZdaPvmSt11align_val_t,
            (void *p, std::size_t n, std::align_val_t a), (p, n, a))
WRAP_DELETE(_ZdlPvSt11align_val_tRKSt9nothrow_t,
            _ZdaPvSt11align_val_tRKSt9nothrow_t,
            (void *p, std::align_val_t a, const std::nothrow_t &tag),
            (p, a, tag))
#undef WRAP_DELETE
#undef WRAP

// Interpose pthread calls at the ELF boundary, including the std::thread
// implementation in the shared C++ library. POSIX specifies the dlsym cast.
extern "C" int pthread_create(pthread_t *thread, const pthread_attr_t *attr,
                              void *(*entry)(void *), void *context) noexcept {
  static auto const real = reinterpret_cast<decltype(&pthread_create)>(
      dlsym(RTLD_NEXT, "pthread_create"));
  static_test::check(real != nullptr);
  if (++attempts == fail_attempt.load())
    return EAGAIN;
  const int status = real(thread, attr, entry, context);
  if (status == 0)
    ++starts;
  return status;
}

extern "C" int pthread_join(pthread_t thread, void **result) {
  static auto const real = reinterpret_cast<decltype(&pthread_join)>(
      dlsym(RTLD_NEXT, "pthread_join"));
  static_test::check(real != nullptr);
  const int status = real(thread, result);
  if (status == 0)
    ++joins;
  return status;
}

extern "C" int pthread_detach(pthread_t thread) noexcept {
  static auto const real = reinterpret_cast<decltype(&pthread_detach)>(
      dlsym(RTLD_NEXT, "pthread_detach"));
  static_test::check(real != nullptr);
  ++detaches;
  return real(thread);
}

namespace static_test {

void fail(std::source_location where) noexcept {
  std::fprintf(stderr, "%s:%u STATIC acceptance check failed\n",
               where.file_name(), where.line());
  std::abort();
}

calls snapshot() noexcept {
  return {allocations.load(), deallocations.load(), attempts.load(),
          starts.load(),      joins.load(),         detaches.load()};
}

void unchanged(calls before, unsigned allowed_starts, unsigned allowed_joins,
               unsigned failed_starts, std::source_location where) noexcept {
  const auto after = snapshot();
  const auto allocation = after.allocation - before.allocation;
  const auto deallocation = after.deallocation - before.deallocation;
  const auto attempt = after.thread_attempt - before.thread_attempt;
  const auto start = after.thread_start - before.thread_start;
  const auto join = after.thread_join - before.thread_join;
  const auto detach = after.thread_detach - before.thread_detach;
  if (allocation || deallocation || attempt != allowed_starts + failed_starts ||
      start != allowed_starts || join != allowed_joins || detach) {
    std::fprintf(stderr,
                 "STATIC resource calls: heap +%u/-%u, thread attempts=%u "
                 "starts=%u joins=%u detaches=%u; expected heap=0, "
                 "attempts=%u starts=%u joins=%u detaches=0\n",
                 allocation, deallocation, attempt, start, join, detach,
                 allowed_starts + failed_starts, allowed_starts, allowed_joins);
    fail(where);
  }
}

void fail_thread_attempt(unsigned attempt) noexcept { fail_attempt = attempt; }

void verify_instrumentation() noexcept {
  const auto initial = snapshot();
  auto *ordinary = ::operator new(sizeof(int));
  auto *array = ::operator new[](16, std::nothrow);
  auto *aligned = ::operator new(128, std::align_val_t{128});
  auto *aligned_array =
      ::operator new[](128, std::align_val_t{128}, std::nothrow);
  check(ordinary && array && aligned && aligned_array);
  ::operator delete(ordinary);
  ::operator delete[](array);
  ::operator delete(aligned, std::align_val_t{128});
  ::operator delete[](aligned_array, std::align_val_t{128});
  auto *memory = std::malloc(16);
  check(memory != nullptr);
  auto *resized = std::realloc(memory, 32);
  if (!resized)
    std::free(memory);
  check(resized != nullptr);
  std::free(resized);
  check(::posix_memalign(&memory, 128, 128) == 0);
  std::free(memory);
  const auto heap = snapshot();
  check(heap.allocation == initial.allocation + 7);
  check(heap.deallocation == initial.deallocation + 6);

  pthread_t thread{};
  auto const entry = +[](void *) -> void * { return nullptr; };
  fail_thread_attempt(heap.thread_attempt + 1);
  check(::pthread_create(&thread, nullptr, entry, nullptr) == EAGAIN);
  fail_thread_attempt(0);
  check(::pthread_create(&thread, nullptr, entry, nullptr) == 0);
  check(::pthread_join(thread, nullptr) == 0);
  unchanged(heap, 1, 1, 1);

  // The hosted pool uses std::thread, not a direct pthread_create reference.
  std::thread worker([] {});
  worker.join();
  const auto after = snapshot();
  check(after.thread_attempt == heap.thread_attempt + 3);
  check(after.thread_start == heap.thread_start + 2);
  check(after.thread_join == heap.thread_join + 2);
  std::puts(
      "STATIC audit controls: heap, thread start/failure and join detected");
}

} // namespace static_test
