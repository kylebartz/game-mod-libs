// Copyright 2026 Kyle Bartz
// SPDX-License-Identifier: MIT

#include "gml/archipelago/items.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <format>
#include <functional>
#include <map>
#include <optional>
#include <random>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include "gml/archipelago/text.h"

namespace gml::archipelago {

// ---------------------------------------------------------------- SaveBinding

bool SaveBinding::Received(int64_t index) const {
  if (index < 0 || index >= applied_count) return false;
  return std::ranges::none_of(held, [index](const auto& h) { return h.index == index; });
}

bool SaveBinding::PickedUp(int player, int64_t location) const {
  return std::ranges::any_of(
      pickups, [&](const auto& p) { return p.player == player && p.location == location; });
}

SaveBinding SaveBinding::Create() {
  std::random_device rd;
  SaveBinding b;
  constexpr std::string_view kDigits = "0123456789abcdef";
  for (int i = 0; i < 16; ++i) b.save_id += kDigits[rd() % kDigits.size()];
  return b;
}

namespace {

auto FindHeldFound(auto& entries, int64_t location) {
  return std::ranges::find_if(
      entries, [location](const HeldItem& h) { return h.item.location == location; });
}

bool PickupMatches(const Item& receipt, const PickupGrant& grant) {
  return grant.item == 0 || grant.item == receipt.item;
}

auto FindPickup(auto& pickups, int player, int64_t location) {
  return std::ranges::find_if(
      pickups, [&](const PickupGrant& p) { return p.player == player && p.location == location; });
}

std::string EncodeHoldReason(std::string_view reason) {
  if (reason.empty()) return "-";
  if (reason == "-") return "%2D";
  return text::Encode(reason);
}

std::optional<std::string> DecodeHoldReason(std::string_view reason) {
  if (reason.empty()) return std::nullopt;
  if (reason == "-") return std::string{};
  return text::Decode(reason);
}

std::optional<HeldEntry> DecodeIndexedHold(std::string_view word, int64_t applied_count,
                                           bool legacy) {
  auto c1 = word.find(':');
  auto c2 = c1 == std::string_view::npos ? c1 : word.find(':', c1 + 1);
  if (c2 == std::string_view::npos || c2 != c1 + 2) return std::nullopt;

  HeldEntry h;
  if (!text::ParseInt(word.substr(0, c1), h.index) || h.index < 0 || h.index >= applied_count) {
    return std::nullopt;
  }
  char const kind = word[c1 + 1];
  if (kind != 't' && kind != 'u') return std::nullopt;
  h.kind = kind == 't' ? HoldKind::kTemporary : HoldKind::kUnsupported;

  auto encoded_reason = word.substr(c2 + 1);
  auto reason = legacy ? text::Decode(encoded_reason) : DecodeHoldReason(encoded_reason);
  if (!reason) return std::nullopt;
  h.reason = legacy && *reason == "-" ? "" : std::move(*reason);
  return h;
}

std::optional<HeldItem> DecodeHeldFound(std::span<const std::string_view> words, int slot) {
  HeldItem h{.item = {.index = -1, .player = slot}, .reason = {}};
  if (!text::ParseInt(words[0], h.item.location) || h.item.location <= 0 ||
      !text::ParseInt(words[1], h.item.item) || !text::ParseInt(words[2], h.item.flags)) {
    return std::nullopt;
  }

  if (words[3] != "t" && words[3] != "u") return std::nullopt;
  h.kind = words[3] == "t" ? HoldKind::kTemporary : HoldKind::kUnsupported;
  auto reason = DecodeHoldReason(words[4]);
  if (!reason) return std::nullopt;
  h.reason = std::move(*reason);
  return h;
}

std::optional<PickupGrant> DecodePickup(std::string_view word) {
  auto c1 = word.find(':');
  auto c2 = c1 == std::string_view::npos ? c1 : word.find(':', c1 + 1);
  PickupGrant p;
  if (c2 == std::string_view::npos || !text::ParseInt(word.substr(0, c1), p.player) ||
      !text::ParseInt(word.substr(c1 + 1, c2 - c1 - 1), p.location) ||
      !text::ParseInt(word.substr(c2 + 1), p.item)) {
    return std::nullopt;
  }
  return p;
}

bool ReadHeldFound(SaveBinding& binding, std::span<const std::string_view> words, size_t& i) {
  constexpr size_t kFields = 5;
  size_t count = 0;
  if (words.size() - i < 2 || words[i] != "held_found" || !text::ParseInt(words[i + 1], count) ||
      (count != 0U && !binding.Bound())) {
    return false;
  }
  i += 2;
  if (count > (words.size() - i) / kFields) return false;

  std::set<int64_t> locations;
  for (size_t k = 0; k < count; ++k, i += kFields) {
    auto h = DecodeHeldFound(words.subspan(i, kFields), binding.slot);
    if (!h || !locations.insert(h->item.location).second) return false;
    auto grant = FindPickup(binding.pickups, binding.slot, h->item.location);
    if (grant != binding.pickups.end() && PickupMatches(h->item, *grant)) return false;
    binding.held_found.push_back(std::move(*h));
  }
  return true;
}

}  // namespace

// Words, except the name, which is the rest of the line. Seeds are digits in practice; any
// seed is %XX-escaped anyway, and "-" stands for none.
std::string SaveBinding::Encode() const {
  // Version 1 readers interpret a decoded dash as an empty indexed hold reason.
  bool const version_two = !held_found.empty() || std::ranges::any_of(held, [](const HeldEntry& h) {
    return h.reason == "-";
  });
  std::string out = version_two ? "archipelago-save 2 id " : "archipelago-save 1 id ";
  out += text::Encode(save_id.empty() ? "-" : save_id) + " applied " +
         std::to_string(applied_count) + " fp " + std::format("{:016x}", fingerprint) + " slot " +
         std::to_string(slot) + " seed " + (seed.empty() ? "-" : text::Encode(seed)) + " held " +
         std::to_string(held.size());

  for (const auto& h : held) {
    out += " " + std::to_string(h.index) + (h.kind == HoldKind::kTemporary ? ":t:" : ":u:") +
           EncodeHoldReason(h.reason);
  }

  out += " pickups " + std::to_string(pickups.size());
  for (const auto& p : pickups) {
    out += " " + std::to_string(p.player) + ":" + std::to_string(p.location) + ":" +
           std::to_string(p.item);
  }

  if (version_two) {
    out += " held_found " + std::to_string(held_found.size());
    for (const auto& h : held_found) {
      out += std::format(" {} {} {} {} {}", h.item.location, h.item.item, h.item.flags,
                         h.kind == HoldKind::kTemporary ? 't' : 'u', EncodeHoldReason(h.reason));
    }
  }

  return out + " name " + text::Encode(slot_name, true);
}

std::optional<SaveBinding> SaveBinding::Decode(std::string_view line) {
  auto words = text::SplitWords(line);
  size_t i = 0;
  auto next = [&]() -> std::string_view { return i < words.size() ? words[i++] : ""; };
  auto expect = [&](std::string_view word) { return next() == word; };
  SaveBinding b;

  if (!expect("archipelago-save")) return std::nullopt;
  auto version = next();
  if ((version != "1" && version != "2") || !expect("id")) return std::nullopt;
  if (version == "2" && line.find_first_of("\r\n") != std::string_view::npos) return std::nullopt;
  auto id = text::Decode(next());
  if (!id) return std::nullopt;
  b.save_id = *id == "-" ? "" : *id;

  if (!expect("applied") || !text::ParseInt(next(), b.applied_count) || b.applied_count < 0) {
    return std::nullopt;
  }
  if (!expect("fp") || !text::ParseInt(next(), b.fingerprint, 16)) return std::nullopt;
  if (!expect("slot") || !text::ParseInt(next(), b.slot)) return std::nullopt;

  if (!expect("seed")) return std::nullopt;
  auto seed = next();
  if (seed != "-") {
    auto s = text::Decode(seed);
    if (!s || s->empty()) return std::nullopt;
    b.seed = *s;
  }

  size_t count = 0;
  if (!expect("held") || !text::ParseInt(next(), count)) return std::nullopt;
  for (size_t k = 0; k < count; ++k) {
    auto h = DecodeIndexedHold(next(), b.applied_count, version == "1");
    if (!h) return std::nullopt;
    b.held.push_back(std::move(*h));
  }

  if (!expect("pickups") || !text::ParseInt(next(), count)) return std::nullopt;
  for (size_t k = 0; k < count; ++k) {
    auto p = DecodePickup(next());
    if (!p) return std::nullopt;
    b.pickups.push_back(*p);
  }

  if (version == "2" && !ReadHeldFound(b, words, i)) return std::nullopt;

  if (next() != "name") return std::nullopt;
  if (i < words.size()) {
    auto name = text::Decode(line.substr(static_cast<size_t>(words[i].data() - line.data())));
    if (!name) return std::nullopt;
    b.slot_name = *name;
  }
  return b;
}

// FNV-1a over item, location and player of each entry, in order.
uint64_t FingerprintStep(uint64_t fp, const Item& item) {
  if (fp == 0) fp = 14695981039346656037ULL;
  auto mix = [&](uint64_t v) {
    for (int i = 0; i < 8; ++i) {
      fp ^= (v >> (8 * i)) & 0xff;
      fp *= 1099511628211ULL;
    }
  };

  mix(static_cast<uint64_t>(item.item));
  mix(static_cast<uint64_t>(item.location));
  mix(static_cast<uint64_t>(static_cast<int64_t>(item.player)));
  return fp;
}

uint64_t Fingerprint(std::span<const Item> items) {
  uint64_t fp = 0;
  for (const auto& i : items) fp = FingerprintStep(fp, i);
  return fp;
}

// ---------------------------------------------------------------- re-sync

namespace {

void AddResyncGrant(ResyncPlan& plan, const Item& entry, const HeldEntry* was) {
  plan.preview.to_grant.push_back(entry);
  HeldEntry h{.index = entry.index, .kind = HoldKind::kTemporary, .reason = {}};
  if (was != nullptr) h = {.index = entry.index, .kind = was->kind, .reason = was->reason};
  plan.binding.held.push_back(std::move(h));
}

void TrackResyncHeldWarning(std::vector<size_t>* offsets, size_t offset, const Item& receipt,
                            const HeldEntry* hold, int slot) {
  if (offsets != nullptr && hold != nullptr && receipt.player == slot) {
    offsets->push_back(offset);
  }
}

}  // namespace

ResyncPlan PlanResync(const SaveBinding& save, std::span<const Item> old_list,
                      std::span<const Item> server) {
  return ItemTracker::BuildResyncPlan(save, old_list, server, nullptr);
}

ResyncPlan ItemTracker::BuildResyncPlan(const SaveBinding& save, std::span<const Item> old_list,
                                        std::span<const Item> server,
                                        std::vector<size_t>* held_warning_offsets) {
  ResyncPlan plan;
  auto& p = plan.preview;
  auto n = static_cast<size_t>(save.applied_count);

  if (n <= server.size() && Fingerprint(server.first(n)) == save.fingerprint) {
    p.status = ResyncPreview::Status::kNotNeeded;
    plan.binding = save;
    return plan;
  }

  if (old_list.size() < n || Fingerprint(old_list.first(n)) != save.fingerprint) {
    p.status = ResyncPreview::Status::kUnavailable;
    return plan;
  }
  p.status = ResyncPreview::Status::kAvailable;

  using Key = std::pair<int, int64_t>;  // (finding player, location)
  std::map<int64_t, const HeldEntry*> held_by_index;
  for (const auto& h : save.held) held_by_index[h.index] = &h;

  std::map<Key, std::deque<Item>> applied;     // real locations the save applied
  std::map<Key, HeldEntry> held;               // real locations the save holds
  std::map<int64_t, int64_t> special_applied;  // per item
  std::map<int64_t, std::deque<const HeldEntry*>> special_held;
  for (size_t k = 0; k < n; ++k) {
    const auto& e = old_list[k];
    auto h = held_by_index.find(static_cast<int64_t>(k));
    bool const is_held = h != held_by_index.end();
    if (e.location > 0) {
      if (is_held) {
        held[{e.player, e.location}] = *h->second;
      } else {
        applied[{e.player, e.location}].push_back(e);
      }
    } else if (is_held) {
      special_held[e.item].push_back(h->second);
    } else {
      ++special_applied[e.item];
    }
  }

  std::map<Key, PickupGrant> ahead;
  for (const auto& g : save.pickups) ahead[{g.player, g.location}] = g;

  SaveBinding& b = plan.binding;
  b = save;
  b.held.clear();
  b.pickups.clear();

  for (const auto& h : save.held_found) {
    held[{save.slot, h.item.location}] = {.index = -1, .kind = h.kind, .reason = h.reason};
  }

  std::map<int64_t, int64_t> special_used;
  std::map<int64_t, int64_t> special_server;

  auto other_item = [&](const Item& e, int64_t had) {
    p.warnings.push_back("location " + std::to_string(e.location) + " of player " +
                         std::to_string(e.player) + " now holds item " + std::to_string(e.item) +
                         ", but the save has item " + std::to_string(had) + " from it; the " +
                         "server's item is given too");
  };
  for (const auto& e : server) {
    if (e.location <= 0) {
      auto& used = special_used[e.item];
      auto& waiting = special_held[e.item];
      if (used < special_applied[e.item]) {
        ++used;  // counted as the same one
        ++special_server[e.item];
      } else if (!waiting.empty()) {
        AddResyncGrant(plan, e, waiting.front());  // the save held one like it: it still gets it
        waiting.pop_front();
      } else {
        ++special_server[e.item];
      }
      // else: more than the save had; reported in `unmatched`, never guessed at
      continue;
    }

    Key const key{e.player, e.location};
    auto h = held.find(key);
    const auto* was_held = h == held.end() ? nullptr : &h->second;
    if (auto a = applied.find(key); a != applied.end() && !a->second.empty()) {
      auto had = a->second.front();
      a->second.pop_front();
      if (had.item == e.item) {
        p.matched.push_back(e);
      } else {
        other_item(e, had.item);
        AddResyncGrant(plan, e, nullptr);
      }
    } else if (auto g = ahead.find(key); g != ahead.end()) {
      auto had = g->second.item;
      if (PickupMatches(e, g->second)) {
        p.matched.push_back(e);
        ahead.erase(g);
      } else {
        TrackResyncHeldWarning(held_warning_offsets, p.warnings.size(), e, was_held, save.slot);
        other_item(e, had);
        AddResyncGrant(plan, e, was_held);
        if (was_held == nullptr) ahead.erase(g);
      }
    } else {
      AddResyncGrant(plan, e, was_held);
    }
    if (h != held.end()) held.erase(h);
  }

  for (const auto& [key, items] : applied) {
    for (const auto& e : items) {
      p.kept.push_back(e);
      b.pickups.push_back({.player = e.player, .location = e.location, .item = e.item});
    }
  }
  for (const auto& [key, g] : ahead) b.pickups.push_back(g);
  std::erase_if(b.held_found,
                [&](const HeldItem& h) { return !held.contains({save.slot, h.item.location}); });
  std::ranges::sort(p.kept, [](const Item& x, const Item& y) { return x.index < y.index; });

  std::map<int64_t, bool> items;
  for (const auto& [item, count] : special_applied) items[item] = true;
  for (const auto& [item, count] : special_server) items[item] = true;
  for (const auto& [item, unused] : items) {
    auto saved = special_applied[item];
    auto now = special_server[item];
    if (saved != now) p.unmatched.push_back({.item = item, .save = saved, .server = now});
  }

  b.applied_count = static_cast<int64_t>(server.size());
  b.fingerprint = Fingerprint(server);
  return plan;
}

// ---------------------------------------------------------------- ItemLedger

void ItemLedger::OnConnected() {
  items_.clear();
  known_ = true;
  live_ = true;
  ++generation_;
}

ItemLedger::Result ItemLedger::OnReceived(int64_t index, std::span<const Item> items) {
  ++generation_;
  if (index == 0) {  // the complete list: replace ours
    items_.assign(items.begin(), items.end());
    known_ = true;
    return Result::kApplied;
  }

  auto size = static_cast<int64_t>(items_.size());
  if (!known_ || index > size) return Result::kNeedSync;

  // index == size appends; index < size overlaps what we have: keep only the new tail. Never
  // compare contents: identical entries are distinct items.
  for (size_t i = 0; i < items.size(); ++i) {
    if (index + static_cast<int64_t>(i) >= static_cast<int64_t>(items_.size())) {
      items_.push_back(items[i]);
    }
  }
  return Result::kApplied;
}

void ItemLedger::Reset() {
  items_.clear();
  known_ = false;
  live_ = false;
  ++generation_;
}

void ItemLedger::SetCached(std::vector<Item> items) {
  items_ = std::move(items);
  known_ = true;
  live_ = false;
  ++generation_;
}

// ---------------------------------------------------------------- ItemTracker

void ItemTracker::Load(SaveBinding binding) {
  LoadWithFoundRetryHook(std::move(binding), {});
  held_pickup_mismatches_.clear();
  warnings_.clear();
}

void ItemTracker::LoadWithFoundRetryHook(SaveBinding binding,
                                         const std::function<void()>& before_found) {
  std::ranges::sort(binding.held,
                    [](const HeldEntry& a, const HeldEntry& b) { return a.index < b.index; });

  std::set<int64_t> due;
  for (const auto& h : binding.held) due.insert(h.index);
  std::vector<Item> found;
  if (!binding.held_found.empty() && before_found) before_found();
  found.reserve(binding.held_found.size());
  for (const auto& h : binding.held_found) found.push_back(h.item);

  binding_ = std::move(binding);
  absorbed_.clear();
  due_ = std::move(due);
  found_ = std::move(found);
  catch_up_end_ = ledger_.Items().size();
  verified_generation_ = ~0ULL;
}

void ItemTracker::OnConnected() {
  ledger_.OnConnected();
  catch_up_end_ = 0;
}

ItemLedger::Result ItemTracker::OnReceived(int64_t index, std::span<const Item> items) {
  auto result = ledger_.OnReceived(index, items);
  if (index == 0 && result == ItemLedger::Result::kApplied) catch_up_end_ = ledger_.Items().size();
  return result;
}

void ItemTracker::ResetSession() {
  ledger_.Reset();
  catch_up_end_ = 0;
}

void ItemTracker::UseLiveList(ItemLedger ledger) noexcept {
  ledger_ = std::move(ledger);
  verified_generation_ = ~0ULL;  // generations of another ledger may repeat ours
  catch_up_end_ = ledger_.Items().size();
}

void ItemTracker::UseCachedList(std::vector<Item> items) {
  ledger_.SetCached(std::move(items));
  verified_generation_ = ~0ULL;  // generations of another ledger may repeat ours
  catch_up_end_ = ledger_.Items().size();
}

ItemTracker::Verdict ItemTracker::Verify() const {
  if (verified_generation_ == ledger_.Generation() && verified_count_ == binding_.applied_count) {
    return verified_;
  }

  const auto& items = ledger_.Items();
  auto n = binding_.applied_count;
  Verdict v = Verdict::kUnknown;
  if (ledger_.Known() && std::cmp_less(items.size(), n)) {
    v = Verdict::kShorter;
  } else if (ledger_.Known()) {
    uint64_t fp = 0;
    for (int64_t i = 0; i < n; ++i) fp = FingerprintStep(fp, items[static_cast<size_t>(i)]);
    v = fp == binding_.fingerprint ? Verdict::kOk : Verdict::kDifferent;
  }

  verified_generation_ = ledger_.Generation();
  verified_count_ = n;
  verified_ = v;
  return v;
}

ItemBatch ItemTracker::Take(size_t max) { return TakeWithConfirmationHook(max, {}); }

ItemBatch ItemTracker::TakeWithConfirmationHook(size_t max,
                                                const std::function<void()>& before_confirmation) {
  ItemBatch batch;
  if (max == 0 || Verify() != Verdict::kOk) return batch;
  if (!Absorb(before_confirmation)) return batch;

  bool const server = ledger_.Live();
  const auto& items = ledger_.Items();
  auto n = static_cast<size_t>(binding_.applied_count);
  size_t const fresh = server ? items.size() - n : 0;
  size_t const due = server ? due_.size() : 0;

  size_t finds = 0;
  for (const auto& item : found_) {
    if (ReceiptTakesPrecedence(item.location)) continue;
    if (finds < max) batch.items.push_back(item);
    ++finds;
  }
  if (finds != 0U) {
    batch.mode = ItemBatch::Mode::kFound;
    batch.remaining = finds - batch.items.size() + due + fresh;
    return batch;
  }

  if (!server) return batch;
  if (due != 0U) {
    batch.mode = ItemBatch::Mode::kRetry;
    for (auto index : due_) {
      if (batch.items.size() == max) break;
      batch.items.push_back(items[static_cast<size_t>(index)]);
    }
    batch.remaining = due - batch.items.size() + fresh;
    return batch;
  }

  if (fresh == 0) return batch;
  size_t count = fresh;
  if (n < catch_up_end_) {
    batch.mode = ItemBatch::Mode::kCatchUp;
    count = catch_up_end_ - n;
  }
  count = std::min(count, max);

  // Stop before an entry that matches a pickup grant: it is applied silently once it is next.
  for (size_t k = n; k < n + count; ++k) {
    const auto& e = items[k];
    if (k > n && (binding_.PickedUp(e.player, e.location) ||
                  (e.player == binding_.slot &&
                   FindHeldFound(binding_.held_found, e.location) != binding_.held_found.end()))) {
      count = k - n;
      break;
    }
  }

  batch.items.assign(items.begin() + static_cast<ptrdiff_t>(n),
                     items.begin() + static_cast<ptrdiff_t>(n + count));
  batch.remaining = fresh - count;
  return batch;
}

const Item* ItemTracker::OwnEntryFromN(int64_t location) const {
  auto entries = std::span(ledger_.Items()).subspan(static_cast<size_t>(binding_.applied_count));
  auto entry = std::ranges::find_if(
      entries, [&](const Item& e) { return e.player == binding_.slot && e.location == location; });
  return entry == entries.end() ? nullptr : &*entry;
}

bool ItemTracker::ReceiptTakesPrecedence(int64_t location) const {
  if (binding_.PickedUp(binding_.slot, location)) return true;
  if (Verify() != Verdict::kOk) return false;
  if (!ledger_.Live() &&
      FindHeldFound(binding_.held_found, location) == binding_.held_found.end()) {
    return false;
  }

  return OwnEntryFromN(location) != nullptr;
}

size_t ItemTracker::Pending() const {
  if (Verify() != Verdict::kOk) return 0;

  auto finds = static_cast<size_t>(std::ranges::count_if(
      found_, [&](const Item& f) { return !ReceiptTakesPrecedence(f.location); }));
  if (!ledger_.Live()) return finds;
  return finds + due_.size() +
         (ledger_.Items().size() - static_cast<size_t>(binding_.applied_count));
}

bool ItemTracker::Advance(int64_t index) {
  if (index != binding_.applied_count || !ledger_.Live() || Verify() != Verdict::kOk ||
      std::cmp_greater_equal(index, ledger_.Items().size())) {
    return false;
  }

  binding_.fingerprint =
      FingerprintStep(binding_.fingerprint, ledger_.Items()[static_cast<size_t>(index)]);
  ++binding_.applied_count;
  verified_count_ = binding_.applied_count;  // still kOk: the new entry came from this list
  return true;
}

bool ItemTracker::MarkApplied(int64_t index) {
  auto& held = binding_.held;
  auto it = std::ranges::find_if(held, [&](const auto& h) { return h.index == index; });
  if (it != held.end()) {
    held.erase(it);
    due_.erase(index);
    ClearHeldPickup(index);
    return true;
  }
  return Advance(index);
}

bool ItemTracker::MarkHeld(int64_t index, HoldKind kind, std::string reason) {
  auto& held = binding_.held;
  auto it = std::ranges::find_if(held, [&](const auto& h) { return h.index == index; });
  if (it != held.end()) {
    it->kind = kind;
    it->reason = std::move(reason);
    due_.erase(index);
    return true;
  }

  if (!Advance(index)) return false;
  held.push_back({.index = index, .kind = kind, .reason = std::move(reason)});
  return true;
}

void ItemTracker::RetryHeld() {
  try {
    QueueRetries({});
  } catch (...) {
    return;  // A failed allocation leaves the previous queues available for a later retry.
  }
}

void ItemTracker::QueueRetries(const std::function<void()>& before_found) {
  std::set<int64_t> due;
  for (const auto& h : binding_.held) {
    if (!due_.contains(h.index)) due.insert(h.index);
  }

  std::vector<Item> found;
  for (const auto& h : binding_.held_found) {
    if (std::ranges::find(found_, h.item.location, &Item::location) != found_.end()) continue;
    if (before_found) before_found();
    found.push_back(h.item);
  }

  found_.insert(found_.end(), found.begin(), found.end());
  due_.merge(due);  // transfers the staged nodes without allocating
}

const Item* ItemTracker::OwnEntryBelowN(int64_t location) const {
  const auto& items = ledger_.Items();
  auto n = std::min(static_cast<size_t>(binding_.applied_count), items.size());
  for (size_t k = 0; k < n; ++k) {
    if (items[k].player == binding_.slot && items[k].location == location) return &items[k];
  }
  return nullptr;
}

bool ItemTracker::Found(int64_t location, int64_t item, int receiver, unsigned flags) {
  if (location <= 0 || !binding_.Bound() || receiver != binding_.slot || !ledger_.Known()) {
    return false;
  }
  if (Verify() != Verdict::kOk) return false;  // a list that isn't this save's can't tell
  if (binding_.PickedUp(receiver, location) || OwnEntryBelowN(location) != nullptr ||
      FindHeldFound(binding_.held_found, location) != binding_.held_found.end()) {
    return false;
  }
  for (const auto& f : found_) {
    if (f.location == location) return false;
  }

  found_.push_back(
      Item{.index = -1, .item = item, .location = location, .player = receiver, .flags = flags});
  return true;
}

bool ItemTracker::MarkFound(int64_t location) { return RecordFoundGrant(location, {}); }

bool ItemTracker::RecordFoundGrant(int64_t location, const std::function<void()>& before_record) {
  auto offer = std::ranges::find(found_, location, &Item::location);
  if (offer == found_.end()) return false;

  try {
    if (before_record) before_record();
    binding_.pickups.push_back(
        {.player = binding_.slot, .location = location, .item = offer->item});
  } catch (...) {
    // If the evidence cannot be appended, keep the offer and hold for a repeat report.
    return false;
  }

  std::erase_if(binding_.held_found,
                [location](const HeldItem& h) { return h.item.location == location; });
  found_.erase(offer);
  return true;
}

bool ItemTracker::MarkFoundHeld(int64_t location, HoldKind kind, std::string reason) try {
  auto offer = std::ranges::find(found_, location, &Item::location);
  if (offer == found_.end()) return false;

  auto& held = binding_.held_found;
  auto h = FindHeldFound(held, location);
  if (h == held.end()) {
    held.push_back({.item = *offer, .kind = kind, .reason = std::move(reason)});
  } else {
    h->kind = kind;
    h->reason = std::move(reason);
  }
  found_.erase(offer);
  return true;
} catch (...) {
  // A new held entry can fail to allocate. Leave the offer available.
  return false;
}

bool ItemTracker::GivenByGame(int64_t location, int64_t item) try {
  return RecordGameGrant(location, item, {});
} catch (...) {
  return false;  // RecordGameGrant leaves the hold intact when it cannot store the evidence.
}

bool ItemTracker::RecordGameGrant(int64_t location, int64_t item,
                                  const std::function<void()>& before_record) {
  int const player = binding_.Bound() ? binding_.slot : -1;
  PickupGrant const grant{.player = player, .location = location, .item = item};

  bool const verified = binding_.Bound() && Verify() == Verdict::kOk;
  bool const live = verified && ledger_.Live();
  const auto* receipt = verified ? OwnEntryBelowN(location) : nullptr;
  if (receipt != nullptr) {
    if (binding_.Received(receipt->index)) return binding_.PickedUp(player, location);
    if (live && PickupMatches(*receipt, grant)) return MarkApplied(receipt->index);
  }

  auto& pickups = binding_.pickups;
  if (auto earlier = FindPickup(pickups, player, location); earlier != pickups.end()) {
    if (!live && item == 0) {
      earlier->item = 0;
      RecordHeldFoundGrant(*earlier);
      return true;
    }
    auto& held = binding_.held_found;
    if (live && FindHeldFound(held, location) != held.end()) {
      const auto* next_receipt = OwnEntryFromN(location);
      if (next_receipt != nullptr && PickupMatches(*next_receipt, grant)) {
        *earlier = grant;
        RecordHeldFoundGrant(grant);
      }
    }
    return true;
  }
  if (before_record) before_record();
  pickups.push_back(grant);
  RecordHeldFoundGrant(grant);
  if (receipt != nullptr && live) WarnHeldPickupMismatch(*receipt, grant);
  return true;
}

void ItemTracker::RecordHeldFoundGrant(const PickupGrant& grant) {
  auto& held = binding_.held_found;
  auto h = FindHeldFound(held, grant.location);
  if (h != held.end()) {
    const auto* receipt =
        ledger_.Live() && Verify() == Verdict::kOk ? OwnEntryFromN(grant.location) : nullptr;
    if (receipt != nullptr) {
      h->item = *receipt;
      h->item.index = -1;
    }
    // Keep both the conflicting hold and its retry until the receipt can be handled in order.
    if (!PickupMatches(h->item, grant)) return;
    held.erase(h);
  }

  std::erase_if(found_, [&](const Item& f) { return f.location == grant.location; });
}

// A held Found item takes its server index as the receipt reaches N. It remains held,
// and only becomes due if it was already due as a Found retry.
bool ItemTracker::ReconcileFound(const Item& receipt) {
  auto& held = binding_.held_found;
  auto h = FindHeldFound(held, receipt.location);
  if (h == held.end()) return false;

  auto offer = std::ranges::find(found_, receipt.location, &Item::location);
  auto& pickups = binding_.pickups;
  auto grant = FindPickup(pickups, receipt.player, receipt.location);
  if (grant != pickups.end() && PickupMatches(receipt, *grant)) {
    absorbed_.push_back(receipt);
    if (!Advance(receipt.index)) {
      absorbed_.pop_back();
      return false;
    }
    pickups.erase(grant);
    held.erase(h);
    if (offer != found_.end()) found_.erase(offer);
    return true;
  }

  std::set<int64_t> retry;
  if (offer != found_.end()) retry.insert(receipt.index);
  binding_.held.push_back({.index = receipt.index, .kind = h->kind, .reason = h->reason});
  if (!Advance(receipt.index)) {
    binding_.held.pop_back();
    return false;
  }

  held.erase(h);
  if (offer != found_.end()) found_.erase(offer);
  due_.merge(retry);
  if (grant != pickups.end()) WarnHeldPickupMismatch(receipt, *grant);
  return true;
}

namespace {

std::string PickupMismatchWarning(const Item& receipt, const PickupGrant& grant) {
  return "the server's item " + std::to_string(receipt.item) + " from location " +
         std::to_string(receipt.location) + " of player " + std::to_string(receipt.player) +
         " is not the item " + std::to_string(grant.item) +
         " the save already has; the server's item is given too";
}

}  // namespace

bool ItemTracker::MatchesPickup(const Item& receipt, const PickupGrant& grant) {
  if (PickupMatches(receipt, grant)) return true;

  warnings_.push_back(PickupMismatchWarning(receipt, grant));
  return false;
}

void ItemTracker::WarnHeldPickupMismatch(const Item& receipt, const PickupGrant& grant) try {
  auto const key = std::pair{receipt.player, receipt.location};
  HeldPickupMismatch const mismatch{
      .index = receipt.index, .receipt_item = receipt.item, .grant_item = grant.item};
  auto [entry, inserted] = held_pickup_mismatches_.try_emplace(key, mismatch);
  if (!inserted && entry->second.receipt_item == receipt.item &&
      entry->second.grant_item == grant.item) {
    return;
  }
  try {
    warnings_.push_back(PickupMismatchWarning(receipt, grant));
  } catch (...) {
    if (inserted) held_pickup_mismatches_.erase(entry);
    return;
  }
  entry->second = mismatch;
} catch (...) {
  return;  // A later pull can retry preparing the diagnostic.
}

void ItemTracker::ClearHeldPickup(int64_t index) {
  std::erase_if(held_pickup_mismatches_,
                [index](const auto& entry) { return entry.second.index == index; });
  if (Verify() != Verdict::kOk || index < 0 || index >= binding_.applied_count) return;

  const auto& receipt = ledger_.Items()[static_cast<size_t>(index)];
  if (receipt.player != binding_.slot || receipt.location <= 0) return;
  auto& pickups = binding_.pickups;
  auto grant = FindPickup(pickups, receipt.player, receipt.location);
  if (grant != pickups.end()) pickups.erase(grant);
}

void ItemTracker::ReconcileResyncPickupWarnings() {
  auto previous = std::exchange(held_pickup_mismatches_, {});
  for (const auto& h : binding_.held) {
    const auto& receipt = ledger_.Items()[static_cast<size_t>(h.index)];
    if (receipt.player != binding_.slot || receipt.location <= 0) continue;
    auto grant = FindPickup(binding_.pickups, receipt.player, receipt.location);
    if (grant == binding_.pickups.end() || PickupMatches(receipt, *grant)) continue;

    auto saved = previous.find({receipt.player, receipt.location});
    if (saved != previous.end() && saved->second.receipt_item == receipt.item &&
        saved->second.grant_item == grant->item) {
      saved->second.index = h.index;
      held_pickup_mismatches_.insert(previous.extract(saved));
    } else {
      WarnHeldPickupMismatch(receipt, *grant);
    }
  }
}

void ItemTracker::AbsorbHeldPickups() {
  auto& held = binding_.held;
  auto& pickups = binding_.pickups;
  for (auto h = held.begin(); h != held.end() && !pickups.empty();) {
    if (h->index < 0 || h->index >= binding_.applied_count) {
      ++h;
      continue;
    }

    const auto& receipt = ledger_.Items()[static_cast<size_t>(h->index)];
    if (receipt.location <= 0 || receipt.player != binding_.slot) {
      ++h;
      continue;
    }
    auto grant = FindPickup(pickups, receipt.player, receipt.location);
    if (grant == pickups.end()) {
      ++h;
      continue;
    }

    if (!PickupMatches(receipt, *grant)) {
      WarnHeldPickupMismatch(receipt, *grant);
      ++h;
      continue;
    }

    absorbed_.push_back(receipt);
    held_pickup_mismatches_.erase({receipt.player, receipt.location});
    due_.erase(h->index);
    h = held.erase(h);
    pickups.erase(grant);
  }
}

// Server entries for this slot's own pickups: one that is next (at N) and matches what was
// granted counts as applied without granting it again. One with another item is offered
// normally (the server's item is granted too) and reported. A find not applied yet gives way
// to the server's entry.
bool ItemTracker::Absorb(const std::function<void()>& before_confirmation) {
  if (!ledger_.Live()) return true;

  try {
    AbsorbHeldPickups();
  } catch (...) {
    // A warning or confirmation could not be recorded. Keep the pending receipt for retry.
    return false;
  }

  const auto& items = ledger_.Items();
  if (!found_.empty()) {
    for (auto k = static_cast<size_t>(binding_.applied_count); k < items.size(); ++k) {
      const auto& e = items[k];
      if (e.player != binding_.slot) continue;
      if (FindHeldFound(binding_.held_found, e.location) == binding_.held_found.end()) {
        std::erase_if(found_, [&](const Item& f) { return f.location == e.location; });
      }
    }
  }

  while (static_cast<size_t>(binding_.applied_count) < items.size()) {
    const auto& e = items[static_cast<size_t>(binding_.applied_count)];
    try {
      if (e.player == binding_.slot && ReconcileFound(e)) continue;
    } catch (...) {
      // Allocating the indexed hold or retry failed. Leave the receipt at N.
      return false;
    }

    auto& pickups = binding_.pickups;
    auto it = std::ranges::find_if(pickups, [&](const PickupGrant& p) {
      return p.player == e.player && p.location == e.location;
    });
    if (it == pickups.end()) return true;

    if (!MatchesPickup(e, *it)) {
      pickups.erase(it);
      return true;
    }

    try {
      if (before_confirmation) before_confirmation();
      absorbed_.push_back(e);
    } catch (...) {
      // Keep the grant and receipt at N so a later pull can confirm it.
      return false;
    }
    pickups.erase(it);
    Advance(e.index);
  }
  return true;
}

std::vector<Item> ItemTracker::TakeAbsorbed() { return std::exchange(absorbed_, {}); }

std::vector<std::string> ItemTracker::TakeWarnings() { return std::exchange(warnings_, {}); }

}  // namespace gml::archipelago
