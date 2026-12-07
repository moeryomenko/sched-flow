#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <sched-flow/memory/resource.hpp>
#include <span>

namespace sched_flow::memory {

// Single-threaded bounded region. Backing storage and this handle must outlive
// every allocation and dependency. Destroy objects before deallocation.
class scratch_resource : public memory_resource {
public:
  class checkpoint {
    friend class scratch_resource;
    checkpoint(const scratch_resource *owner, std::size_t offset,
               std::uint64_t generation) noexcept
        : owner_(owner), offset_(offset), generation_(generation) {}
    const scratch_resource *owner_;
    std::size_t offset_;
    std::uint64_t generation_;
  };

  explicit scratch_resource(std::span<std::byte> backing) noexcept
      : backing_(backing) {}
  scratch_resource(const scratch_resource &) = delete;
  scratch_resource &operator=(const scratch_resource &) = delete;
  void *try_allocate(std::size_t bytes, std::size_t alignment,
                     allocation_properties properties = {}) noexcept override;
  void deallocate(void *pointer, std::size_t bytes,
                  std::size_t alignment) noexcept override;
  bool is_equal(const memory_resource &other) const noexcept override;
  [[nodiscard]] checkpoint mark() const noexcept {
    return {this, offset_, generation_};
  }
  [[nodiscard]] bool rewind(checkpoint point) noexcept;
  [[nodiscard]] bool reset() noexcept;

protected:
  [[nodiscard]] virtual bool dependencies_complete() const noexcept {
    return true;
  }

private:
  std::span<std::byte> backing_;
  std::size_t offset_{};
  std::size_t live_{};
  std::uint64_t generation_{};
};

// Every operation, callback, cancellation handler and external reference
// that can access the region must own a dependency until it has finished.
class flow_resource final : public scratch_resource {
public:
  class dependency {
  public:
    dependency(const dependency &) = delete;
    dependency &operator=(const dependency &) = delete;
    dependency(dependency &&other) noexcept;
    dependency &operator=(dependency &&other) noexcept;
    ~dependency();
    void reset() noexcept;

  private:
    friend class flow_resource;
    explicit dependency(flow_resource &owner) noexcept : owner_(&owner) {}
    flow_resource *owner_;
  };
  explicit flow_resource(std::span<std::byte> backing) noexcept
      : scratch_resource(backing) {}
  [[nodiscard]] dependency retain() noexcept;

protected:
  [[nodiscard]] bool dependencies_complete() const noexcept override {
    return dependencies_.load(std::memory_order_acquire) == 0;
  }

private:
  std::atomic<std::size_t> dependencies_{};
};
} // namespace sched_flow::memory
