#include <sched-flow/memory.hpp>

#include <bit>
#include <cerrno>
#include <cstring>
#include <exception>

#if defined(__linux__)
#include <pthread.h>
#include <sys/mman.h>
#include <unistd.h>
#endif

namespace sched_flow::memory {
namespace {

#if defined(__linux__)
auto map_pages(void *, std::size_t bytes) noexcept
    -> std::expected<std::span<std::byte>, int> {
  auto *address = mmap(nullptr, bytes, PROT_READ | PROT_WRITE,
                       MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if (address == MAP_FAILED) {
    return std::unexpected(errno);
  }
  return std::span{static_cast<std::byte *>(address), bytes};
}

void unmap_pages(void *, std::span<std::byte> bytes) noexcept {
  if (munmap(bytes.data(), bytes.size()) != 0) {
    std::terminate();
  }
}

auto advise(std::span<std::byte> bytes, int advice) noexcept
    -> arena_step_result {
  if (madvise(bytes.data(), bytes.size(), advice) == 0) {
    return {arena_step_status::applied};
  }
  auto const error = errno;
  return {error == EINVAL || error == ENOSYS || error == EOPNOTSUPP
              ? arena_step_status::unsupported
              : arena_step_status::failed,
          error};
}

auto prepare_pages(void *, std::span<std::byte> bytes, arena_stage stage,
                   arena_descriptor const &descriptor) noexcept
    -> arena_step_result {
  switch (stage) {
  case arena_stage::huge_pages:
#if defined(MADV_HUGEPAGE) && defined(MADV_NOHUGEPAGE)
    return advise(bytes,
                  descriptor.huge_pages == arena_huge_pages::prefer_transparent
                      ? MADV_HUGEPAGE
                      : MADV_NOHUGEPAGE);
#else
    return {arena_step_status::unsupported};
#endif
  case arena_stage::population:
#if defined(MADV_POPULATE_READ) && defined(MADV_POPULATE_WRITE)
    return advise(bytes, descriptor.population == arena_population::write
                             ? MADV_POPULATE_WRITE
                             : MADV_POPULATE_READ);
#else
    return {arena_step_status::unsupported};
#endif
  case arena_stage::locking:
    if (mlock(bytes.data(), bytes.size()) == 0) {
      return {arena_step_status::applied};
    }
    return {arena_step_status::failed, errno};
  default:
    return {arena_step_status::unsupported};
  }
}
#endif

} // namespace

auto native_arena_backend() noexcept
    -> std::expected<arena_backend, arena_issue> {
#if defined(__linux__)
  auto const page_size = sysconf(_SC_PAGESIZE);
  if (page_size <= 0 ||
      !std::has_single_bit(static_cast<std::size_t>(page_size))) {
    return std::unexpected(
        arena_issue{arena_stage::layout, memory_error::unsupported});
  }

  return arena_backend{nullptr, static_cast<std::size_t>(page_size), map_pages,
                       prepare_pages, unmap_pages};
#else
  return std::unexpected(
      arena_issue{arena_stage::mapping, memory_error::unsupported});
#endif
}

auto reclamation_domain::service_supported() noexcept -> bool {
#if defined(__linux__)
  return true;
#else
  return false;
#endif
}

auto reclamation_domain::start_native_service() noexcept -> int {
#if defined(__linux__)
  pthread_t handle{};

  static_assert(sizeof(handle) <= sizeof(service_handle_));

  auto const error = pthread_create(&handle, nullptr, service_entry, this);
  if (error == 0) {
    std::memcpy(service_handle_, &handle, sizeof(handle));
  }

  return error;
#else
  return ENOSYS;
#endif
}

auto reclamation_domain::join_native_service() noexcept -> int {
#if defined(__linux__)
  pthread_t handle{};
  std::memcpy(&handle, service_handle_, sizeof(handle));

  return pthread_join(handle, nullptr);
#else
  return ENOSYS;
#endif
}

} // namespace sched_flow::memory
