#include "registration.hpp"

#include "native.hpp"

#include <atomic>
#include <cerrno>
#include <limits>
#include <new>
#include <utility>

namespace sched_flow::io::uring {
namespace {
std::atomic<std::uint64_t> next_generation{1};
constexpr unsigned index_bits = 20;
constexpr unsigned tag_bits = index_bits + 1;
constexpr std::uint64_t buffer_tag_bit = std::uint64_t{1} << index_bits;
constexpr std::uint64_t index_mask = buffer_tag_bit - 1;

std::uint64_t generation() noexcept {
  const auto value = next_generation.fetch_add(1, std::memory_order_relaxed);
  if (value >= (registration_id_bit >> tag_bits))
    control_failure("registration generation exhausted");

  return value;
}

__u64 tag_for(unsigned index, std::uint64_t generation, bool buffer) noexcept {
  return registration_id_bit | (generation << tag_bits) | index |
         (buffer ? buffer_tag_bit : 0);
}

std::unexpected<std::error_code> failure(int error) noexcept {
  return std::unexpected(std::error_code{error, std::generic_category()});
}

int one_entry(int result) noexcept {
  if (result >= 0 && result != 1)
    control_failure("unexpected registration update count", result);

  return result < 0 ? -result : 0;
}

registration_shutdown shutdown_error(int error) noexcept {
  if (error == EINTR || error == EAGAIN || error == EBUSY || error == ENOMEM)
    return registration_shutdown::draining;
  control_failure("fixed table teardown failed", error);
}
} // namespace

registration_table::registration_table(io_uring &ring, fixed_config config,
                                       unsigned direct_files) noexcept
    : ring_(ring), config_(config), direct_files_(direct_files),
      thread_(std::this_thread::get_id()) {}

registration_table::~registration_table() {
  if (!files_.empty() || !buffers_.empty() || pending_)
    control_failure("registration table destroyed before shutdown");
}

void registration_table::check_owner() const noexcept {
  if (thread_ != std::this_thread::get_id())
    control_failure("registration outside owner thread");
}

int registration_table::initialize(bool clone_destination) noexcept {
  check_owner();
  // Bound allocation and keep index/retirement tag representations disjoint.
  if (config_.files > (1U << index_bits) || config_.buffers > (1U << 14U) ||
      direct_files_ > config_.files)
    return EINVAL;
  try {
    files_.resize(config_.files);

    if (!clone_destination)
      buffers_.resize(config_.buffers);

    if (!buffers_.empty())
      buffer_accesses_ = std::make_shared<buffer_accesses>();
  } catch (std::bad_alloc const &) {
    return ENOMEM;
  }
  if (!files_.empty()) {
    const int result = io_uring_register_files_sparse(&ring_, config_.files);
    if (result < 0)
      return -result;
  }

  if (direct_files_) {
    const int result =
        io_uring_register_file_alloc_range(&ring_, 0, direct_files_);
    if (result < 0)
      return -result;
  }

  if (!buffers_.empty()) {
    const int result =
        io_uring_register_buffers_sparse(&ring_, config_.buffers);
    if (result < 0)
      return -result;
  }

  return 0;
}

std::expected<unsigned, std::error_code>
registration_table::clone_source_count() const noexcept {
  check_owner();
  if (sealed_ || cloned_ || buffers_.empty())
    return failure(EOPNOTSUPP);
  if (buffer_accesses_.use_count() > 1)
    return failure(EBUSY);
  return static_cast<unsigned>(buffers_.size());
}

int registration_table::clone_buffers_from(
    registration_table &source) noexcept {
  check_owner();
  if (sealed_ || !buffers_.empty() || &source == this)
    return EBUSY;
  const auto count = source.clone_source_count();
  if (!count)
    return count.error().value();
  if (*count != config_.buffers)
    return EINVAL;

  std::vector<buffer_slot> snapshot;
  try {
    snapshot.resize(*count);
  } catch (std::bad_alloc const &) {
    return ENOMEM;
  }
  for (unsigned index = 0; index != *count; ++index) {
    const auto &entry = source.buffers_[index];
    if (entry.live) {
      snapshot[index].live = entry.live;
      snapshot[index].generation = generation();
    }
  }

  // Use only the whole-table operation, on process-owned rings with ordinary
  // ring fds. The kernel also checks that both rings share memory accounting.
  const auto result = io_uring_clone_buffers(&ring_, &source.ring_);
  if (result < 0)
    return -result;
  if (result != 0)
    control_failure("unexpected buffer clone result", result);

  buffers_.swap(snapshot);

  buffer_accesses_ = source.buffer_accesses_;
  cloned_ = true;

  return 0;
}

std::expected<fixed_buffer, std::error_code>
registration_table::cloned_buffer(unsigned index) const noexcept {
  check_owner();
  if (!cloned_ || sealed_)
    return failure(EOPNOTSUPP);
  if (index >= buffers_.size())
    return failure(EINVAL);
  if (!buffers_[index].live)
    return failure(ENOENT);
  return fixed_buffer{index, buffers_[index].generation};
}

void registration_table::abandon_startup() noexcept {
  // The fail path has not exposed the ring, so there are no installed entries.
  files_.clear();
  buffers_.clear();
  buffer_accesses_.reset();
}

bool registration_table::eligible(
    native_resource const &resource) const noexcept {
  return resource.service_ &&
         resource.service_->port_.registrations() == this &&
         resource.descriptor_.number >= 0 &&
         resource.descriptor_.kind == descriptor_kind::ordinary &&
         !resource.transfers_.is_sealed() && !resource.fixed_.generation &&
         !resource.fixed_retiring_;
}

registration_table::file_slot *
registration_table::find(fixed_file key) noexcept {
  if (!key.generation || key.index >= files_.size())
    return nullptr;

  auto &slot = files_[key.index];

  return slot.live && slot.live->fixed_ == key ? &slot : nullptr;
}

registration_table::buffer_slot *
registration_table::find(fixed_buffer key) noexcept {
  if (!key.generation || key.index >= buffers_.size())
    return nullptr;

  auto &slot = buffers_[key.index];

  return slot.generation == key.generation ? &slot : nullptr;
}

std::expected<fixed_file, std::error_code>
registration_table::install_file(unsigned index,
                                 native_resource &resource) noexcept {
  const fixed_file key{index, generation()};
  const __u64 tag = tag_for(index, key.generation, false);

  const auto error = one_entry(io_uring_register_files_update_tag(
      &ring_, index, &resource.descriptor_.number, &tag, 1));
  if (error)
    return failure(error);

  files_[index].live = &resource;
  resource.fixed_ = key;

  return key;
}

int registration_table::retire_file(file_slot &slot) noexcept {
  auto &resource = *slot.live;

  const int empty = -1;

  const auto error = one_entry(io_uring_register_files_update_tag(
      &ring_, resource.fixed_.index, &empty, nullptr, 1));
  if (!error) {
    slot.retired_generation = resource.fixed_.generation;
    slot.retiring = std::exchange(slot.live, nullptr);
    resource.fixed_ = {};
    resource.fixed_retiring_ = true;
    ++pending_;
  }

  return error;
}

std::expected<fixed_file, std::error_code>
registration_table::register_file(unsigned index,
                                  native_resource &resource) noexcept {
  check_owner();
  if (sealed_ || files_.empty())
    return failure(EOPNOTSUPP);
  if (index < direct_files_ || index >= files_.size() || !eligible(resource))
    return failure(EINVAL);
  const auto &slot = files_[index];
  if (slot.live || slot.retiring || slot.quarantined_generation ||
      !resource.transfers_.empty())
    return failure(EBUSY);
  return install_file(index, resource);
}

std::expected<fixed_file, std::error_code>
registration_table::update_file(fixed_file old,
                                native_resource &replacement) noexcept {
  check_owner();
  if (sealed_ || files_.empty())
    return failure(EOPNOTSUPP);
  auto *slot = find(old);
  if (!slot)
    return failure(ESTALE);
  if (!eligible(replacement))
    return failure(EINVAL);
  if (slot->retiring || !slot->live->transfers_.empty() ||
      !replacement.transfers_.empty())
    return failure(EBUSY);
  // On Linux 6.12 a failed in-place file update may already have removed the
  // old entry. Separate removal from insertion to make recovery unambiguous.
  if (const auto error = retire_file(*slot))
    return failure(error);

  return install_file(old.index, replacement);
}

std::expected<void, std::error_code>
registration_table::remove_file(fixed_file file) noexcept {
  check_owner();
  if (files_.empty())
    return failure(EOPNOTSUPP);
  auto *slot = find(file);
  if (!slot)
    return failure(ESTALE);
  if (slot->retiring || !slot->live->transfers_.empty())
    return failure(EBUSY);
  if (const auto error = retire_file(*slot))
    return failure(error);

  return {};
}

registration_table::file_close
registration_table::close_file(native_resource &resource) noexcept {
  if (resource.fixed_retiring_)
    return file_close::waiting;

  if (!resource.fixed_.generation)
    return file_close::ready;

  auto *slot = find(resource.fixed_);
  if (!slot || slot->live != &resource)
    control_failure("invalid fixed file close generation");
  if (slot->retiring)
    return file_close::waiting;
  if (const auto error = retire_file(*slot)) {
    // The failed single-entry removal leaves the registration intact.
    // Quarantine it until synchronous table teardown; close the ordinary
    // descriptor independently and report the incomplete cleanup.
    slot->quarantined_generation = resource.fixed_.generation;
    slot->live = nullptr;
    resource.fixed_ = {};
    resource.fixed_close_error_ = error;

    return file_close::ready;
  }

  return file_close::progressed;
}

std::expected<fixed_buffer, std::error_code>
registration_table::change_buffer(unsigned index,
                                  memory::buffer_lease const *region) noexcept {
  auto &slot = buffers_[index];
  if (slot.retiring || slot.active)
    return failure(EBUSY);
  iovec vec{};

  fixed_buffer key{index, 0};
  if (region) {
    auto bytes = region->writable_bytes();
    if (!bytes || bytes->empty())
      return failure(EINVAL);
    vec = {bytes->data(), bytes->size()};
    key.generation = generation();
  }
  const __u64 tag = region ? tag_for(index, key.generation, true) : 0;

  const auto error = one_entry(
      io_uring_register_buffers_update_tag(&ring_, index, &vec, &tag, 1));
  if (error)
    return failure(error);

  if (slot.live) {
    slot.retiring = std::move(slot.live);
    slot.retired_generation = slot.generation;
    ++pending_;
  }

  slot.generation = key.generation;

  if (region)
    slot.live = *region;

  return key;
}

std::expected<fixed_buffer, std::error_code>
registration_table::register_buffer(
    unsigned index, memory::buffer_lease const &region) noexcept {
  check_owner();
  if (sealed_ || buffers_.empty() || cloned_)
    return failure(EOPNOTSUPP);
  if (index >= buffers_.size())
    return failure(EINVAL);
  if (buffers_[index].live)
    return failure(EBUSY);
  return change_buffer(index, &region);
}

std::expected<fixed_buffer, std::error_code>
registration_table::update_buffer(fixed_buffer old,
                                  memory::buffer_lease const &region) noexcept {
  check_owner();
  if (sealed_ || buffers_.empty() || cloned_)
    return failure(EOPNOTSUPP);
  if (!find(old))
    return failure(ESTALE);
  return change_buffer(old.index, &region);
}

std::expected<void, std::error_code>
registration_table::remove_buffer(fixed_buffer buffer) noexcept {
  check_owner();
  if (buffers_.empty() || cloned_)
    return failure(EOPNOTSUPP);
  if (!find(buffer))
    return failure(ESTALE);
  const auto removed = change_buffer(buffer.index, nullptr);
  if (!removed)
    return std::unexpected(removed.error());

  return {};
}

std::errc registration_table::validate(fixed_buffer key,
                                       memory::buffer_lease const &access,
                                       bool write_to_memory) noexcept {
  const auto *slot = find(key);

  if (buffers_.empty())
    return std::errc::not_supported;

  if (!slot)
    return std::errc::invalid_argument;
  if (!access || access.identity() != slot->live.identity())
    return std::errc::invalid_argument;

  if (write_to_memory && access.mode() != memory::access_mode::read_write)
    return std::errc::permission_denied;

  const auto region = slot->live.bytes();

  const auto slice = access.bytes();
  // Avoid end-address addition, including for a zero-length slice.
  const auto base = reinterpret_cast<std::uintptr_t>(region.data());

  const auto start = reinterpret_cast<std::uintptr_t>(slice.data());
  if (start < base || start - base > region.size() ||
      slice.size() > region.size() - (start - base))
    return std::errc::invalid_argument;

  return {};
}

bool registration_table::acquire(fixed_buffer buffer, buffer_access &access,
                                 std::span<std::byte const> bytes,
                                 bool writes) noexcept {
  auto *slot = find(buffer);
  if (!slot || !buffer_accesses_ || !access.bytes.empty() || bytes.empty() ||
      slot->active == std::numeric_limits<unsigned>::max())
    control_failure("invalid fixed buffer acquisition");

  auto &head = buffer_accesses_->head;
  // Track preexisting source work so it participates immediately when
  // cloning succeeds. Ordinary unpaired FIXED retains its access contract.
  if (cloned_ || buffer_accesses_.use_count() > 1) {
    const auto start = reinterpret_cast<std::uintptr_t>(bytes.data());

    for (auto *peer = head; peer; peer = peer->next) {
      if (!writes && !peer->writes)
        continue;

      const auto other = reinterpret_cast<std::uintptr_t>(peer->bytes.data());

      const bool overlaps = start <= other ? other - start < bytes.size()
                                           : start - other < peer->bytes.size();
      if (overlaps)
        return false;
    }
  }

  access = {head, bytes, writes};
  head = &access;
  ++slot->active;

  return true;
}

void registration_table::release(fixed_buffer buffer,
                                 buffer_access &access) noexcept {
  auto *slot = find(buffer);
  if (!slot || !slot->active || !buffer_accesses_ || access.bytes.empty())
    control_failure("invalid fixed buffer release");

  auto **link = &buffer_accesses_->head;
  while (*link && *link != &access)
    link = &(*link)->next;
  if (!*link)
    control_failure("fixed access missing from registration ledger");

  *link = access.next;
  access = {};
  --slot->active;
}

void registration_table::complete(std::uint64_t tag, unsigned flags,
                                  int result) noexcept {
  check_owner();

  if (flags || result || !pending_ || (tag >> 61U) != 1)
    control_failure("invalid registration completion", result);

  const auto retired = (tag & ~registration_id_bit) >> tag_bits;
  const auto index = tag & index_mask;

  if (!retired)
    control_failure("zero registration completion generation");
  if (tag & buffer_tag_bit) {
    if (index >= buffers_.size() ||
        buffers_[index].retired_generation != retired)
      control_failure("unknown buffer registration completion");

    auto &slot = buffers_[index];

    slot.retiring.reset();
    slot.retired_generation = 0;
  } else {
    if (index >= files_.size() || files_[index].retired_generation != retired)
      control_failure("unknown file registration completion");

    auto &slot = files_[index];

    if (slot.retiring)
      slot.retiring->fixed_retiring_ = false;

    slot.retiring = nullptr;
    slot.retired_generation = 0;
  }

  --pending_;
}

registration_shutdown registration_table::shutdown() noexcept {
  check_owner();

  if (pending_)
    return registration_shutdown::draining;
  // Explicitly remove tagged entries before table teardown. This retains
  // backing through release and avoids relying on whole-table tag behavior.
  for (; !cloned_ && shutdown_buffer_ < buffers_.size(); ++shutdown_buffer_) {
    if (!buffers_[shutdown_buffer_].live)
      continue;
    if (const auto removed = change_buffer(shutdown_buffer_, nullptr); !removed)
      return shutdown_error(removed.error().value());

    return registration_shutdown::draining;
  }

  for (; shutdown_file_ < files_.size(); ++shutdown_file_) {
    auto &slot = files_[shutdown_file_];

    if (slot.live)
      control_failure("registration shutdown with attached file");

    if (!slot.quarantined_generation)
      continue;

    const int empty = -1;
    if (const auto error = one_entry(io_uring_register_files_update_tag(
            &ring_, shutdown_file_, &empty, nullptr, 1)))
      return shutdown_error(error);

    slot.retired_generation = std::exchange(slot.quarantined_generation, 0);
    ++pending_;

    return registration_shutdown::draining;
  }

  if (!buffers_.empty()) {
    // The clone has untagged nodes and native service is already quiescent.
    // Retain every clone lease through successful synchronous unregister.
    if (const int result = io_uring_unregister_buffers(&ring_); result != 0)
      return shutdown_error(-result);

    buffers_.clear();
    buffer_accesses_.reset();
  }

  if (!files_.empty()) {
    if (const int result = io_uring_unregister_files(&ring_); result != 0)
      return shutdown_error(-result);

    files_.clear();
  }

  return registration_shutdown::complete;
}

} // namespace sched_flow::io::uring
