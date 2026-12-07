#pragma once

#include <cstddef>
#include <memory>
#include <sched-flow/memory/resource.hpp>

namespace sched_flow::memory {

// One owner thread at a time; all other threads may deallocate. Keep this
// resource, its binding and all adapters alive as documented in docs/memory.
class worker_resource final : public memory_resource {
public:
  worker_resource();
  ~worker_resource() override;
  worker_resource(worker_resource const &) = delete;
  worker_resource &operator=(worker_resource const &) = delete;

  // Bind/retire and allocation/collection are owner-session operations.
  // Bind returns false when unavailable or already bound. Retire on the
  // binding thread after its operations have quiesced.
  [[nodiscard]] bool bind() noexcept;
  void retire() noexcept;
  [[nodiscard]] std::size_t collect(std::size_t max_blocks,
                                    std::size_t max_slabs) noexcept;
  void *try_allocate(std::size_t bytes, std::size_t alignment,
                     allocation_properties properties = {}) noexcept override;
  void deallocate(void *pointer, std::size_t bytes,
                  std::size_t alignment) noexcept override;
  bool is_equal(memory_resource const &other) const noexcept override;

private:
  struct implementation;
  std::unique_ptr<implementation> impl_;
};
} // namespace sched_flow::memory
