// Copyright 2026 Kyle Bartz
// SPDX-License-Identifier: MIT

// Items: a save's binding to a slot and what it has received, the session's copy of the
// server's item list, and handing items to the game. See SPEC.md ("Items"). Pure logic: no I/O,
// no threads.
#ifndef ARCHIPELAGO_INCLUDE_GML_ARCHIPELAGO_ITEMS_H_
#define ARCHIPELAGO_INCLUDE_GML_ARCHIPELAGO_ITEMS_H_

#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace gml::archipelago {

// One entry of a slot's ReceivedItems list.
struct Item {
  int64_t index = 0;  // position in the slot's item list: the instance's identity
  int64_t item = 0;
  int64_t location = 0;  // where it was found: -1 cheat console, -2 server (starting inventory)
  int player = 0;        // the slot that found it (0: the server)
  unsigned flags = 0;    // 1 progression, 2 useful, 4 trap
};

enum class HoldKind : uint8_t {
  kTemporary,    // can't be applied right now (inventory full, wrong place): retried
  kUnsupported,  // this mod version can't apply it (an unknown item, a bug): an update may
};

struct HeldItem {
  Item item;  // index, item, location and finding player
  HoldKind kind = HoldKind::kTemporary;
  std::string reason;
};

struct HeldEntry {
  int64_t index = 0;
  HoldKind kind = HoldKind::kTemporary;
  std::string reason;  // for the player
};

// A grant for a real (player, location) that is not yet matched to a server entry. A matching
// receipt is applied silently. If a different receipt stays held, the grant is kept for re-sync
// until that hold is applied (SPEC.md, "Own-world items at pickup").
struct PickupGrant {
  int player = 0;  // the slot that found it (-1: the save's slot, once it is bound)
  int64_t location = 0;
  int64_t item = 0;  // 0: whichever item the server has there (the game gave it, unscouted)
};

// What the game stores in its save, written in the same save write as the items' effects.
struct SaveBinding {
  std::string save_id;  // random, made when the save is created; names its unbound check log
  std::string seed;     // empty: not bound to a slot yet
  int slot = -1;
  std::string slot_name;
  int64_t applied_count = 0;    // N: entries [0, N) are received, except the held ones
  std::vector<HeldEntry> held;  // entries below N not applied yet, in index order
  uint64_t fingerprint = 0;     // of entries [0, N) (item, location, player): detects another list
  std::vector<PickupGrant> pickups;  // grants still tracked separately from server entries

  std::vector<HeldItem> held_found;  // deferred Found items awaiting a server index

  [[nodiscard]] bool Bound() const { return !seed.empty(); }
  // Received(k) = k < N && k not held
  [[nodiscard]] bool Received(int64_t index) const;

  // A new, unbound save with a random save_id.
  static SaveBinding Create();
  [[nodiscard]] bool PickedUp(int player, int64_t location) const;
  // One line of text (SPEC.md, "Saves"). Version 2 carries
  // held Found items and preserves literal dash reasons in indexed holds.
  [[nodiscard]] std::string Encode() const;
  static std::optional<SaveBinding> Decode(std::string_view line);
};

// The fingerprint after appending `item` to a prefix with fingerprint `fp`.
uint64_t FingerprintStep(uint64_t fp, const Item& item);
uint64_t Fingerprint(std::span<const Item> items);

// Re-syncing a save with a server whose list no longer matches it (SPEC.md, "Server
// rollback"). Entries are matched by Archipelago identity, (finding player, location), which is
// unique for real locations (> 0). Special locations (starting inventory, cheats) can't be
// matched and are only counted per item.
struct ResyncPreview {
  enum class Status : uint8_t {
    kNotNeeded,    // the server's list matches the save
    kAvailable,    // a re-sync can be done; see below
    kUnavailable,  // old list missing or damaged, or Resync could not prepare the plan or retries
    kNotReady,     // the server hasn't confirmed it has processed the resent checks yet: wait for
                   // event::ResyncReady
  };
  struct Count {
    int64_t item = 0;
    int64_t save = 0;    // applied by the save, from special locations
    int64_t server = 0;  // in the server's list, from special locations (except those given
                         // again because the save held one like it)
  };
  Status status = Status::kNotNeeded;
  std::vector<Item> matched;          // server entries the save has already applied
  std::vector<Item> to_grant;         // server entries the save doesn't have: delivered as Retry
  std::vector<Item> kept;             // applied by the save, not on the server (yet): kept, and
                                      // applied silently when the server sends them again
  std::vector<Count> unmatched;       // special-location items whose counts differ: reported only
  std::vector<std::string> warnings;  // for the mod's log: the same identity with another item, ...
};

struct ResyncPlan {
  ResyncPreview preview;
  SaveBinding binding;  // the save rebuilt against the server's list (if kAvailable)
};

// `old_list`: the list the save was built from (its first N entries must match the save's
// fingerprint, else the plan is kUnavailable). `server`: the server's current list.
ResyncPlan PlanResync(const SaveBinding& save, std::span<const Item> old_list,
                      std::span<const Item> server);

// A run of items handed to the game, all of one kind.
struct ItemBatch {
  enum class Mode : uint8_t {
    kCatchUp,  // the backlog from N after connecting or loading a save: apply silently and show
               // one summary ("received 37 items")
    kLive,     // arrived during play: worth a notification each
    kRetry,    // held items, offered again
    kFound,    // own-world items from checks, including retries before a server index is known
               // (index -1; report them by location)
  };
  Mode mode = Mode::kLive;
  std::vector<Item> items;  // in index order
  size_t remaining = 0;     // still to offer after this batch (of any mode)
};

// The session's copy of the server's list, rebuilt from ReceivedItems packets.
class ItemLedger {
 public:
  enum class Result : uint8_t {
    kApplied,   // the list is up to date
    kNeedSync,  // a packet was missed: send Sync (and the checks) and wait for the full list
  };

  // A new slot connection: the full list (index 0) follows in the same frame unless it is
  // empty, so the list is known (and empty) from here on.
  void OnConnected();
  // A ReceivedItems packet: `index` is the position of items[0].
  Result OnReceived(int64_t index, std::span<const Item> items);
  void Reset();  // a different room or slot: forget everything
  // The list as cached on disk at the last connection: known, but not live.
  void SetCached(std::vector<Item> items);
  [[nodiscard]] bool Live() const { return live_; }

  [[nodiscard]] bool Known() const { return known_; }
  [[nodiscard]] const std::vector<Item>& Items() const { return items_; }
  [[nodiscard]] uint64_t Generation() const {
    return generation_;
  }  // changes when the list is replaced

 private:
  std::vector<Item> items_;
  bool known_ = false;
  bool live_ = false;
  uint64_t generation_ = 0;
};

// Hands a save's items to the game: new entries from N in order, and held entries again when
// they are due. Owns the save's binding while it is loaded.
class ItemTracker {
 public:
  enum class Verdict : uint8_t {
    kUnknown,    // the server's list isn't known yet
    kOk,         // the list starts with what this save has received
    kShorter,    // the list is shorter than N
    kDifferent,  // the first N entries differ (fingerprint)
  };

  void Load(SaveBinding binding);  // a save was loaded: all of its backlog is catch-up, and its
                                   // held entries are due
  const SaveBinding& Binding() const { return binding_; }
  SaveBinding& Binding() { return binding_; }

  // The server's list, as for ItemLedger. A list replaced in full (on connect) is backlog for
  // this save (catch-up); entries appended later are live.
  void OnConnected();
  ItemLedger::Result OnReceived(int64_t index, std::span<const Item> items);
  void ResetSession();                           // a different room or slot
  void UseCachedList(std::vector<Item> items);   // offline: the list as last seen (not live)
  void UseLiveList(ItemLedger ledger) noexcept;  // the session's list, for this save's slot
  const ItemLedger& Ledger() const { return ledger_; }

  Verdict Verify() const;
  // The known list doesn't match the save (kShorter or kDifferent): nothing is offered.
  [[nodiscard]] bool RolledBack() const {
    auto v = Verify();
    return v == Verdict::kShorter || v == Verdict::kDifferent;
  }

  // Up to `max` items: own-world finds first (Found), then due held entries (Retry), then new
  // entries from N (CatchUp or Live, never mixed). Server entries need a live list that passes
  // Verify(); a known list that doesn't (a server rollback) stops every item, finds too. Before
  // that, server entries matching pickup grants are applied silently (see TakeAbsorbed()).
  ItemBatch Take(size_t max);
  // Items not offered yet plus due held ones and finds.
  size_t Pending() const;

  // The game applied entry `index`: the next new one (index == N), or a held one.
  [[nodiscard]] bool MarkApplied(int64_t index);
  // The game can't apply entry `index` now: the next new one (it is held and N moves on, so
  // later items keep flowing), or a held one (its reason is updated; due again on retry).
  [[nodiscard]] bool MarkHeld(int64_t index, HoldKind kind, std::string reason);
  // Offer every held entry again (at a safe point the game chooses).
  void RetryHeld();

  // Own-world grants at pickup. A check at `location`, whose scouted item `item` goes to
  // `receiver`: if that is this save's slot, the save doesn't have the item yet and the server's
  // list is known (live or cached), the item is offered as a Found item. Returns true if so.
  bool Found(int64_t location, int64_t item, int receiver, unsigned flags);
  // The game granted a Found item: it is recorded in the save's pickups.
  [[nodiscard]] bool MarkFound(int64_t location);
  // Defer a Found item by location, or update its reason on retry.
  [[nodiscard]] bool MarkFoundHeld(int64_t location, HoldKind kind, std::string reason);
  // The game itself gave the own-world item at `location` (`item`, or 0 if it isn't known):
  // record the grant so a matching receipt is never offered. A differing receipt can still be
  // offered. For an unbound save record the grant for the slot it binds to. False if the save
  // already applied the server's entry and has no separate grant to record, or if recording
  // failed.
  [[nodiscard]] bool GivenByGame(int64_t location, int64_t item);
  // Server entries applied silently because they matched a pickup grant, since the last call.
  std::vector<Item> TakeAbsorbed();
  std::vector<std::string> TakeWarnings();

 private:
  friend class Client;
  friend ResyncPlan PlanResync(const SaveBinding& save, std::span<const Item> old_list,
                               std::span<const Item> server);

  // Held mismatch warnings stay in the preview and are published through the tracker.
  static ResyncPlan BuildResyncPlan(const SaveBinding& save, std::span<const Item> old_list,
                                    std::span<const Item> server,
                                    std::vector<size_t>* held_warning_offsets);

  // Stage the new retry queues before replacing the binding. The hook is for client fault tests.
  void LoadWithFoundRetryHook(SaveBinding binding, const std::function<void()>& before_found);

  // Stage additions before committing either retry queue. The hook is for client fault tests.
  void QueueRetries(const std::function<void()>& before_found);
  // Consume already-given evidence for items that were held before the list became available.
  void AbsorbHeldPickups();
  // Keep publication state for the discrepancies that survived re-sync.
  void ReconcileResyncPickupWarnings();
  // Warn once per indexed hold while the differing grant is retained.
  void WarnHeldPickupMismatch(const Item& receipt, const PickupGrant& grant);
  [[nodiscard]] bool RecordFoundGrant(int64_t location, const std::function<void()>& before_record);
  // Records the grant, letting Client handle an evidence allocation failure.
  [[nodiscard]] bool RecordGameGrant(int64_t location, int64_t item,
                                     const std::function<void()>& before_record);
  // Retire the grant evidence after applying the differing indexed item.
  void ClearHeldPickup(int64_t index);
  // Report when the server has a different item from the one the game gave.
  [[nodiscard]] bool MatchesPickup(const Item& receipt, const PickupGrant& grant);
  bool Advance(int64_t index);  // N == index: fingerprint it and move N on
  ItemBatch TakeWithConfirmationHook(size_t max, const std::function<void()>& before_confirmation);
  [[nodiscard]] bool HasAbsorbed() const { return !absorbed_.empty(); }
  // Process pickups and held Found receipts at N. The hook is for client fault tests.
  [[nodiscard]] bool Absorb(const std::function<void()>& before_confirmation);
  // Whether a known receipt at or above N blocks this Found offer.
  [[nodiscard]] bool ReceiptTakesPrecedence(int64_t location) const;
  // Keep a conflicting location hold and its due state until the live receipt can resolve it.
  void RecordHeldFoundGrant(const PickupGrant& grant);
  // A receipt for this slot and location at or above N, in a verified list.
  [[nodiscard]] const Item* OwnEntryFromN(int64_t location) const;
  // Transfer a location hold to its server index when the receipt is next.
  [[nodiscard]] bool ReconcileFound(const Item& receipt);
  // The receipt at this slot and location in the handled prefix, if present.
  [[nodiscard]] const Item* OwnEntryBelowN(int64_t location) const;

  SaveBinding binding_;
  ItemLedger ledger_;
  size_t catch_up_end_ = 0;  // entries before this index are backlog
  struct HeldPickupMismatch {
    int64_t index = -1;
    int64_t receipt_item = 0;
    int64_t grant_item = 0;
  };
  // Tracks prepared warnings by finding player and location while the receipt stays held.
  std::map<std::pair<int, int64_t>, HeldPickupMismatch> held_pickup_mismatches_;
  std::set<int64_t> due_;    // held entries to offer again
  std::vector<Item> found_;  // own-world finds to offer (index -1)
  std::vector<Item> absorbed_;
  std::vector<std::string> warnings_;  // pending publication for the loaded save
  mutable uint64_t verified_generation_ = ~0ULL;
  mutable int64_t verified_count_ = -1;
  mutable Verdict verified_ = Verdict::kUnknown;
};

}  // namespace gml::archipelago

#endif  // ARCHIPELAGO_INCLUDE_GML_ARCHIPELAGO_ITEMS_H_
