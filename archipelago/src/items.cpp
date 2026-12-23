#include "gml/archipelago/items.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <deque>
#include <map>
#include <optional>
#include <random>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include "text.hpp"

namespace gml::archipelago {

// ---------------------------------------------------------------- SaveBinding

bool SaveBinding::received(int64_t index) const {
  if (index < 0 || index >= applied_count) return false;
  return std::ranges::none_of(held, [index](const auto& h) { return h.index == index; });
}

bool SaveBinding::picked_up(int player, int64_t location) const {
  return std::ranges::any_of(
      pickups, [&](const auto& p) { return p.player == player && p.location == location; });
}

SaveBinding SaveBinding::create() {
  std::random_device rd;
  SaveBinding b;
  for (int i = 0; i < 16; ++i) b.save_id += "0123456789abcdef"[rd() % 16];
  return b;
}

// Words, except the name, which is the rest of the line. Seeds are digits in practice; any
// seed is %XX-escaped anyway, and "-" stands for none.
std::string SaveBinding::encode() const {
  char fp[17];
  std::snprintf(fp, sizeof fp, "%016llx", static_cast<unsigned long long>(fingerprint));

  std::string out = "archipelago-save 1 id " + text::encode(save_id.empty() ? "-" : save_id) +
                    " applied " + std::to_string(applied_count) + " fp " + fp + " slot " +
                    std::to_string(slot) + " seed " + (seed.empty() ? "-" : text::encode(seed)) +
                    " held " + std::to_string(held.size());

  for (const auto& h : held) {
    out += " " + std::to_string(h.index) + (h.kind == HoldKind::Temporary ? ":t:" : ":u:") +
           text::encode(h.reason.empty() ? "-" : h.reason);
  }

  out += " pickups " + std::to_string(pickups.size());
  for (const auto& p : pickups) {
    out += " " + std::to_string(p.player) + ":" + std::to_string(p.location) + ":" +
           std::to_string(p.item);
  }

  return out + " name " + text::encode(slot_name, true);
}

std::optional<SaveBinding> SaveBinding::decode(std::string_view line) {
  auto words = text::split_words(line);
  size_t i = 0;
  auto next = [&]() -> std::string_view { return i < words.size() ? words[i++] : ""; };
  auto expect = [&](std::string_view word) { return next() == word; };
  SaveBinding b;

  if (!expect("archipelago-save") || !expect("1") || !expect("id")) return std::nullopt;
  auto id = text::decode(next());
  if (!id) return std::nullopt;
  b.save_id = *id == "-" ? "" : *id;

  if (!expect("applied") || !text::parse_int(next(), b.applied_count) || b.applied_count < 0) {
    return std::nullopt;
  }
  if (!expect("fp") || !text::parse_int(next(), b.fingerprint, 16)) return std::nullopt;
  if (!expect("slot") || !text::parse_int(next(), b.slot)) return std::nullopt;

  if (!expect("seed")) return std::nullopt;
  auto seed = next();
  if (seed != "-") {
    auto s = text::decode(seed);
    if (!s || s->empty()) return std::nullopt;
    b.seed = *s;
  }

  size_t count = 0;
  if (!expect("held") || !text::parse_int(next(), count)) return std::nullopt;
  for (size_t k = 0; k < count; ++k) {
    auto word = next();
    auto c1 = word.find(':');
    auto c2 = c1 == std::string_view::npos ? c1 : word.find(':', c1 + 1);
    if (c2 == std::string_view::npos || c2 != c1 + 2) return std::nullopt;

    HeldEntry h;
    if (!text::parse_int(word.substr(0, c1), h.index)) return std::nullopt;
    char const kind = word[c1 + 1];
    if (kind != 't' && kind != 'u') return std::nullopt;
    h.kind = kind == 't' ? HoldKind::Temporary : HoldKind::Unsupported;

    auto reason = text::decode(word.substr(c2 + 1));
    if (!reason) return std::nullopt;
    h.reason = *reason == "-" ? "" : *reason;

    if (h.index < 0 || h.index >= b.applied_count) return std::nullopt;
    b.held.push_back(std::move(h));
  }

  if (!expect("pickups") || !text::parse_int(next(), count)) return std::nullopt;
  for (size_t k = 0; k < count; ++k) {
    auto word = next();
    auto c1 = word.find(':');
    auto c2 = c1 == std::string_view::npos ? c1 : word.find(':', c1 + 1);
    PickupGrant p;
    if (c2 == std::string_view::npos || !text::parse_int(word.substr(0, c1), p.player) ||
        !text::parse_int(word.substr(c1 + 1, c2 - c1 - 1), p.location) ||
        !text::parse_int(word.substr(c2 + 1), p.item)) {
      return std::nullopt;
    }
    b.pickups.push_back(p);
  }

  if (next() != "name") return std::nullopt;
  if (i < words.size()) {
    auto name = text::decode(line.substr(static_cast<size_t>(words[i].data() - line.data())));
    if (!name) return std::nullopt;
    b.slot_name = *name;
  }
  return b;
}

// FNV-1a over item, location and player of each entry, in order.
uint64_t fingerprint_step(uint64_t fp, const Item& item) {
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

uint64_t fingerprint(std::span<const Item> items) {
  uint64_t fp = 0;
  for (const auto& i : items) fp = fingerprint_step(fp, i);
  return fp;
}

// ---------------------------------------------------------------- re-sync

ResyncPlan plan_resync(const SaveBinding& save, std::span<const Item> old_list,
                       std::span<const Item> server) {
  ResyncPlan plan;
  auto& p = plan.preview;
  auto n = static_cast<size_t>(save.applied_count);

  if (n <= server.size() && fingerprint(server.first(n)) == save.fingerprint) {
    p.status = ResyncPreview::Status::NotNeeded;
    plan.binding = save;
    return plan;
  }

  if (old_list.size() < n || fingerprint(old_list.first(n)) != save.fingerprint) {
    p.status = ResyncPreview::Status::Unavailable;
    return plan;
  }
  p.status = ResyncPreview::Status::Available;

  using Key = std::pair<int, int64_t>;  // (finding player, location)
  std::map<int64_t, const HeldEntry*> held_by_index;
  for (const auto& h : save.held) held_by_index[h.index] = &h;

  std::map<Key, std::deque<Item>> applied;     // real locations the save applied
  std::map<Key, const HeldEntry*> held;        // real locations the save holds
  std::map<int64_t, int64_t> special_applied;  // per item
  std::map<int64_t, std::deque<const HeldEntry*>> special_held;
  for (size_t k = 0; k < n; ++k) {
    const auto& e = old_list[k];
    auto h = held_by_index.find(static_cast<int64_t>(k));
    bool const is_held = h != held_by_index.end();
    if (e.location > 0) {
      if (is_held) {
        held[{e.player, e.location}] = h->second;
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

  std::map<int64_t, int64_t> special_used;
  std::map<int64_t, int64_t> special_server;
  auto grant = [&](const Item& e, const HeldEntry* was) {
    p.to_grant.push_back(e);
    HeldEntry h{.index = e.index,
                .kind = HoldKind::Temporary,
                .reason = {}};  // no reason: the mod words it
    if (was) h = {.index = e.index, .kind = was->kind, .reason = was->reason};
    b.held.push_back(std::move(h));
  };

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
        grant(e, waiting.front());  // the save held one like it: it still gets it
        waiting.pop_front();
      } else {
        ++special_server[e.item];
      }
      // else: more than the save had; reported in `unmatched`, never guessed at
      continue;
    }

    Key const key{e.player, e.location};
    if (auto a = applied.find(key); a != applied.end() && !a->second.empty()) {
      auto had = a->second.front();
      a->second.pop_front();
      if (had.item == e.item) {
        p.matched.push_back(e);
      } else {
        other_item(e, had.item);
        grant(e, nullptr);
      }
    } else if (auto g = ahead.find(key); g != ahead.end()) {
      auto had = g->second.item;
      ahead.erase(g);
      if (had == e.item || had == 0) {  // 0: the game gave whatever was there
        p.matched.push_back(e);
      } else {
        other_item(e, had);
        grant(e, nullptr);
      }
    } else {
      auto h = held.find(key);
      grant(e, h == held.end() ? nullptr : h->second);
      if (h != held.end()) held.erase(h);
    }
  }

  for (const auto& [key, items] : applied) {
    for (const auto& e : items) {
      p.kept.push_back(e);
      b.pickups.push_back({.player = e.player, .location = e.location, .item = e.item});
    }
  }
  for (const auto& [key, g] : ahead) b.pickups.push_back(g);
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
  b.fingerprint = fingerprint(server);
  return plan;
}

// ---------------------------------------------------------------- ItemLedger

void ItemLedger::on_connected() {
  items_.clear();
  known_ = true;
  live_ = true;
  ++generation_;
}

ItemLedger::Result ItemLedger::on_received(int64_t index, std::span<const Item> items) {
  ++generation_;
  if (index == 0) {  // the complete list: replace ours
    items_.assign(items.begin(), items.end());
    known_ = true;
    return Result::Applied;
  }

  auto size = static_cast<int64_t>(items_.size());
  if (!known_ || index > size) return Result::NeedSync;

  // index == size appends; index < size overlaps what we have: keep only the new tail. Never
  // compare contents: identical entries are distinct items.
  for (size_t i = 0; i < items.size(); ++i) {
    if (index + static_cast<int64_t>(i) >= static_cast<int64_t>(items_.size())) {
      items_.push_back(items[i]);
    }
  }
  return Result::Applied;
}

void ItemLedger::reset() {
  items_.clear();
  known_ = false;
  live_ = false;
  ++generation_;
}

void ItemLedger::set_cached(std::vector<Item> items) {
  items_ = std::move(items);
  known_ = true;
  live_ = false;
  ++generation_;
}

// ---------------------------------------------------------------- ItemTracker

void ItemTracker::load(SaveBinding binding) {
  binding_ = std::move(binding);
  std::ranges::sort(binding_.held,
                    [](const HeldEntry& a, const HeldEntry& b) { return a.index < b.index; });

  due_.clear();
  found_.clear();
  for (const auto& h : binding_.held) due_.insert(h.index);  // a new session retries them
  catch_up_end_ = ledger_.items().size();
  verified_generation_ = ~0ULL;
}

void ItemTracker::on_connected() {
  ledger_.on_connected();
  catch_up_end_ = 0;
}

ItemLedger::Result ItemTracker::on_received(int64_t index, std::span<const Item> items) {
  auto result = ledger_.on_received(index, items);
  if (index == 0 && result == ItemLedger::Result::Applied) catch_up_end_ = ledger_.items().size();
  return result;
}

void ItemTracker::reset_session() {
  ledger_.reset();
  catch_up_end_ = 0;
}

void ItemTracker::use_live_list(const ItemLedger& ledger) {
  ledger_ = ledger;
  verified_generation_ = ~0ULL;  // generations of another ledger may repeat ours
  catch_up_end_ = ledger_.items().size();
}

void ItemTracker::use_cached_list(std::vector<Item> items) {
  ledger_.set_cached(std::move(items));
  verified_generation_ = ~0ULL;  // generations of another ledger may repeat ours
  catch_up_end_ = ledger_.items().size();
}

ItemTracker::Verdict ItemTracker::verify() const {
  if (verified_generation_ == ledger_.generation() && verified_count_ == binding_.applied_count) {
    return verified_;
  }

  const auto& items = ledger_.items();
  auto n = binding_.applied_count;
  Verdict v = Verdict::Unknown;
  if (ledger_.known() && std::cmp_less(items.size(), n)) {
    v = Verdict::Shorter;
  } else if (ledger_.known()) {
    uint64_t fp = 0;
    for (int64_t i = 0; i < n; ++i) fp = fingerprint_step(fp, items[static_cast<size_t>(i)]);
    v = fp == binding_.fingerprint ? Verdict::Ok : Verdict::Different;
  }

  verified_generation_ = ledger_.generation();
  verified_count_ = n;
  verified_ = v;
  return v;
}

ItemBatch ItemTracker::take(size_t max) {
  ItemBatch batch;
  if (max == 0 || rolled_back()) return batch;
  absorb();

  bool const server = ledger_.live() && verify() == Verdict::Ok;
  const auto& items = ledger_.items();
  auto n = static_cast<size_t>(binding_.applied_count);
  size_t const fresh = server ? items.size() - n : 0;
  size_t const due = server ? due_.size() : 0;

  if (!found_.empty()) {
    batch.mode = ItemBatch::Mode::Found;
    size_t const count = std::min(max, found_.size());
    batch.items.assign(found_.begin(), found_.begin() + static_cast<std::ptrdiff_t>(count));
    batch.remaining = found_.size() - count + due + fresh;
    return batch;
  }

  if (!server) return batch;
  if (due != 0U) {
    batch.mode = ItemBatch::Mode::Retry;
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
    batch.mode = ItemBatch::Mode::CatchUp;
    count = catch_up_end_ - n;
  }
  count = std::min(count, max);

  // Stop before an entry that matches a pickup grant: it is applied silently once it is next.
  for (size_t k = n; k < n + count; ++k) {
    const auto& e = items[k];
    if (k > n && binding_.picked_up(e.player, e.location)) {
      count = k - n;
      break;
    }
  }

  batch.items.assign(items.begin() + static_cast<std::ptrdiff_t>(n),
                     items.begin() + static_cast<std::ptrdiff_t>(n + count));
  batch.remaining = fresh - count;
  return batch;
}

size_t ItemTracker::pending() const {
  if (rolled_back()) return 0;
  if (!ledger_.live() || verify() != Verdict::Ok) return found_.size();

  // finds whose server entry has come give way to it (see absorb())
  const auto& items = ledger_.items();
  size_t finds = 0;
  for (const auto& f : found_) {
    bool superseded = false;
    for (auto k = static_cast<size_t>(binding_.applied_count); k < items.size(); ++k) {
      superseded =
          superseded || (items[k].player == binding_.slot && items[k].location == f.location);
    }
    finds += superseded ? 0 : 1;
  }
  return finds + due_.size() + (items.size() - static_cast<size_t>(binding_.applied_count));
}

bool ItemTracker::advance(int64_t index) {
  if (index != binding_.applied_count || !ledger_.live() || verify() != Verdict::Ok ||
      std::cmp_greater_equal(index, ledger_.items().size())) {
    return false;
  }

  binding_.fingerprint =
      fingerprint_step(binding_.fingerprint, ledger_.items()[static_cast<size_t>(index)]);
  ++binding_.applied_count;
  verified_count_ = binding_.applied_count;  // still Ok: the new entry came from this list
  return true;
}

bool ItemTracker::mark_applied(int64_t index) {
  auto& held = binding_.held;
  auto it = std::ranges::find_if(held, [&](const auto& h) { return h.index == index; });
  if (it != held.end()) {
    held.erase(it);
    due_.erase(index);
    return true;
  }
  return advance(index);
}

bool ItemTracker::mark_held(int64_t index, HoldKind kind, std::string reason) {
  auto& held = binding_.held;
  auto it = std::ranges::find_if(held, [&](const auto& h) { return h.index == index; });
  if (it != held.end()) {
    it->kind = kind;
    it->reason = std::move(reason);
    due_.erase(index);
    return true;
  }

  if (!advance(index)) return false;
  held.push_back({.index = index, .kind = kind, .reason = std::move(reason)});
  return true;
}

void ItemTracker::retry_held() {
  for (const auto& h : binding_.held) due_.insert(h.index);
}

bool ItemTracker::has_own_entry_below_n(int64_t location) const {
  const auto& items = ledger_.items();
  auto n = std::min(static_cast<size_t>(binding_.applied_count), items.size());
  for (size_t k = 0; k < n; ++k) {
    if (items[k].player == binding_.slot && items[k].location == location) return true;
  }
  return false;
}

bool ItemTracker::found(int64_t location, int64_t item, int receiver, unsigned flags) {
  if (!binding_.bound() || receiver != binding_.slot || !ledger_.known()) return false;
  if (verify() != Verdict::Ok) return false;  // a list that isn't this save's can't tell
  if (binding_.picked_up(receiver, location) || has_own_entry_below_n(location)) return false;
  for (const auto& f : found_) {
    if (f.location == location) return false;
  }

  found_.push_back(
      Item{.index = -1, .item = item, .location = location, .player = receiver, .flags = flags});
  return true;
}

bool ItemTracker::mark_found(int64_t location) {
  for (auto it = found_.begin(); it != found_.end(); ++it) {
    if (it->location == location) {
      binding_.pickups.push_back({.player = binding_.slot, .location = location, .item = it->item});
      found_.erase(it);
      return true;
    }
  }
  return false;
}

bool ItemTracker::given_by_game(int64_t location, int64_t item) {
  int const player = binding_.bound() ? binding_.slot : -1;
  std::erase_if(found_, [&](const Item& f) { return f.location == location; });
  if (binding_.picked_up(player, location)) return true;

  if (binding_.bound() && ledger_.known() && verify() == Verdict::Ok &&
      has_own_entry_below_n(location)) {
    return false;
  }

  binding_.pickups.push_back({.player = player, .location = location, .item = item});
  return true;
}

// Server entries for this slot's own pickups: one that is next (at N) and matches what was
// granted counts as applied without granting it again. One with another item is offered
// normally (the server's item is granted too) and reported. A find not applied yet gives way
// to the server's entry.
void ItemTracker::absorb() {
  if (!ledger_.live() || verify() != Verdict::Ok) return;

  const auto& items = ledger_.items();
  if (!found_.empty()) {
    for (auto k = static_cast<size_t>(binding_.applied_count); k < items.size(); ++k) {
      const auto& e = items[k];
      if (e.player != binding_.slot) continue;
      std::erase_if(found_, [&](const Item& f) { return f.location == e.location; });
    }
  }

  while (static_cast<size_t>(binding_.applied_count) < items.size()) {
    const auto& e = items[static_cast<size_t>(binding_.applied_count)];
    auto& pickups = binding_.pickups;
    auto it = std::ranges::find_if(pickups, [&](const PickupGrant& p) {
      return p.player == e.player && p.location == e.location;
    });
    if (it == pickups.end()) return;

    if (it->item != 0 && it->item != e.item) {
      warnings_.push_back("the server's item " + std::to_string(e.item) + " from location " +
                          std::to_string(e.location) + " of player " + std::to_string(e.player) +
                          " is not the item " + std::to_string(it->item) +
                          " the save already has; the server's item is given too");
      pickups.erase(it);
      return;
    }

    pickups.erase(it);
    absorbed_.push_back(e);
    advance(e.index);
  }
}

std::vector<Item> ItemTracker::take_absorbed() { return std::exchange(absorbed_, {}); }

std::vector<std::string> ItemTracker::take_warnings() { return std::exchange(warnings_, {}); }

}  // namespace gml::archipelago
