#include "credit_ledger.hpp"

#include <limits>
#include <utility>

namespace sched_flow::memory::detail {

credit_ledger::credit_ledger(std::span<credit_owner_storage> owners,
                             std::size_t budget) noexcept
    : owners_(owners), budget_(budget) {}

credit_owner_storage const *
credit_ledger::find(credit_owner_id owner) const noexcept {
  if (owner.slot >= owners_.size())
    return nullptr;

  auto const &slot = owners_[owner.slot];

  return slot.active_ && slot.generation_ == owner.generation ? &slot : nullptr;
}

credit_owner_storage *credit_ledger::find(credit_owner_id owner) noexcept {
  if (std::as_const(*this).find(owner))
    return &owners_[owner.slot];

  return nullptr;
}

std::uint64_t credit_ledger::next_sequence() noexcept {
  return sequence_ == std::numeric_limits<std::uint64_t>::max() ? 0
                                                                : ++sequence_;
}

std::optional<credit_owner_id>
credit_ledger::attach(std::size_t slot) noexcept {
  if (slot >= owners_.size() || owners_[slot].active_)
    return {};

  auto const generation = next_sequence();
  if (!generation)
    return {};

  owners_[slot] = {};
  owners_[slot].generation_ = generation;
  owners_[slot].active_ = true;

  return credit_owner_id{slot, generation};
}

bool credit_ledger::detach(credit_owner_id owner) noexcept {
  auto *slot = find(owner);
  if (!slot || slot->committed_ || slot->reservation_ || slot->shrink_)
    return false;

  slot->active_ = false;

  return true;
}

bool credit_ledger::finish_drained_owner(credit_owner_id owner) noexcept {
  auto *slot = find(owner);
  if (!slot || slot->cached_ || slot->reservation_)
    return false;

  committed_ -= slot->committed_;
  slot->active_ = false;

  return true;
}

bool credit_ledger::grow(credit_owner_id owner, std::size_t grant) noexcept {
  auto *slot = find(owner);
  if (!slot || slot->shrink_ || debt() || grant < slot->committed_)
    return false;

  auto const added = grant - slot->committed_;
  if (added > budget_ - committed_)
    return false;

  committed_ += added;
  slot->committed_ = grant;

  return true;
}

void credit_ledger::set_budget(std::size_t budget) noexcept {
  budget_ = budget;

  if (debt())
    for (auto &slot : owners_)
      slot.publishable_ = false;
}

std::size_t credit_ledger::debt() const noexcept {
  return committed_ > budget_ ? committed_ - budget_ : 0;
}

std::optional<credit_snapshot>
credit_ledger::snapshot(credit_owner_id owner) const noexcept {
  auto const *slot = find(owner);
  if (!slot)
    return {};

  return credit_snapshot{slot->committed_, slot->cached_, slot->reserved_,
                         slot->shrink_ ? std::optional{slot->shrink_target_}
                                       : std::nullopt};
}

bool credit_ledger::admits(credit_owner_storage const &owner,
                           std::size_t bytes) const noexcept {
  return bytes && !debt() && !owner.shrink_ &&
         bytes <= owner.committed_ - owner.cached_ - owner.reserved_;
}

std::optional<credit_ticket>
credit_ledger::reserve(credit_owner_id owner, std::size_t bytes) noexcept {
  auto *slot = find(owner);
  if (!slot || slot->reservation_ || !admits(*slot, bytes))
    return {};

  auto const sequence = next_sequence();
  if (!sequence)
    return {};

  slot->reservation_ = sequence;
  slot->reserved_ = bytes;
  slot->publishable_ = true;

  return credit_ticket{owner, sequence};
}

bool credit_ledger::publish(credit_ticket ticket) noexcept {
  auto *slot = find(ticket.owner);
  if (!slot || !ticket.sequence || ticket.sequence != slot->reservation_)
    return false;

  auto const publishable = slot->publishable_;
  if (publishable)
    slot->cached_ += slot->reserved_;

  slot->reservation_ = 0;
  slot->reserved_ = 0;
  slot->publishable_ = false;

  return publishable;
}

bool credit_ledger::cancel(credit_ticket ticket) noexcept {
  auto *slot = find(ticket.owner);
  if (!slot || !ticket.sequence || ticket.sequence != slot->reservation_)
    return false;

  slot->reservation_ = 0;
  slot->reserved_ = 0;
  slot->publishable_ = false;

  return true;
}

bool credit_ledger::release_cached(credit_owner_id owner,
                                   std::size_t bytes) noexcept {
  auto *slot = find(owner);
  if (!slot || bytes > slot->cached_)
    return false;

  slot->cached_ -= bytes;

  return true;
}

bool credit_ledger::transfer_cached(credit_owner_id source,
                                    credit_owner_id destination,
                                    std::size_t bytes) noexcept {
  auto *from = find(source);

  auto *to = find(destination);
  if (!from || !to || from == to || bytes > from->cached_ ||
      !admits(*to, bytes))
    return false;

  to->cached_ += bytes;
  from->cached_ -= bytes;

  return true;
}

std::optional<credit_ticket>
credit_ledger::request_shrink(credit_owner_id owner,
                              std::size_t target) noexcept {
  auto *slot = find(owner);
  if (!slot ||
      target >= (slot->shrink_ ? slot->shrink_target_ : slot->committed_))
    return {};

  auto const sequence = next_sequence();
  if (!sequence)
    return {};

  slot->shrink_target_ = target;
  slot->shrink_ = sequence;
  slot->publishable_ = false;

  return credit_ticket{owner, sequence};
}

bool credit_ledger::acknowledge(credit_ticket ticket) noexcept {
  auto *slot = find(ticket.owner);
  if (!slot || !ticket.sequence || ticket.sequence != slot->shrink_ ||
      slot->reservation_ || slot->cached_ > slot->shrink_target_)
    return false;

  committed_ -= slot->committed_ - slot->shrink_target_;
  slot->committed_ = slot->shrink_target_;
  slot->shrink_ = 0;

  return true;
}

bool credit_ledger::acknowledge_drained(credit_owner_id owner) noexcept {
  auto const *slot = find(owner);
  return slot && acknowledge({owner, slot->shrink_});
}

} // namespace sched_flow::memory::detail
