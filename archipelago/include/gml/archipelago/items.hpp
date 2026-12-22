// Items: a save's binding to a slot and what it has received, the session's copy of the
// server's item list, and handing items to the game. See SPEC.md ("Items"). Pure logic: no I/O,
// no threads.
#pragma once

#include <cstdint>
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

enum class HoldKind {
  Temporary,    // can't be applied right now (inventory full, wrong place): retried
  Unsupported,  // this mod version can't apply it (an unknown item, a bug): an update may
};

struct HeldEntry {
  int64_t index = 0;
  HoldKind kind = HoldKind::Temporary;
  std::string reason;  // for the player
};

// An own-world item the game granted when the player picked it up, before the server sent its
// entry (see SPEC.md, "Own-world items at pickup").
struct PickupGrant {
  int64_t location = 0;
  int64_t item = 0;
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
  std::vector<PickupGrant> pickups;  // granted at pickup, the server's entry not applied yet

  bool bound() const { return !seed.empty(); }
  // received(k) = k < N && k not held
  bool received(int64_t index) const;

  // A new, unbound save with a random save_id.
  static SaveBinding create();
  bool picked_up(int64_t location) const;
  // One line of text: "archipelago-save 1 id ... applied ... fp ... slot ... seed ... held ...
  // pickups ... name ...".
  std::string encode() const;
  static std::optional<SaveBinding> decode(std::string_view text);
};

// The fingerprint after appending `item` to a prefix with fingerprint `fp`.
uint64_t fingerprint_step(uint64_t fp, const Item& item);

// A run of items handed to the game, all of one kind.
struct ItemBatch {
  enum class Mode {
    CatchUp,  // the backlog from N after connecting or loading a save: apply silently and show
              // one summary ("received 37 items")
    Live,     // arrived during play: worth a notification each
    Retry,    // held items, offered again
    Found,    // own-world items from this save's checks, granted before the server sends them
              // (index -1; report them with mark_found(location))
  };
  Mode mode = Mode::Live;
  std::vector<Item> items;  // in index order
  size_t remaining = 0;     // still to offer after this batch (of any mode)
};

// Counts a run of items per item id, in order of first appearance, so a game can add 37 of one
// item in one call. Use the entries themselves where order matters (progressive items).
std::vector<std::pair<int64_t, int64_t>> count_by_item(std::span<const Item> items);

// The session's copy of the server's list, rebuilt from ReceivedItems packets.
class ItemLedger {
 public:
  enum class Result {
    Applied,   // the list is up to date
    NeedSync,  // a packet was missed: send Sync (and the checks) and wait for the full list
  };

  // A new slot connection: the full list (index 0) follows in the same frame unless it is
  // empty, so the list is known (and empty) from here on.
  void on_connected();
  // A ReceivedItems packet: `index` is the position of items[0].
  Result on_received(int64_t index, std::span<const Item> items);
  void reset();  // a different room or slot: forget everything
  // The list as cached on disk at the last connection: known, but not live.
  void set_cached(std::vector<Item> items);
  bool live() const { return live_; }

  bool known() const { return known_; }
  const std::vector<Item>& items() const { return items_; }
  uint64_t generation() const { return generation_; }  // changes when the list is replaced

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
  enum class Verdict {
    Unknown,    // the server's list isn't known yet
    Ok,         // the list starts with what this save has received
    Shorter,    // the list is shorter than N
    Different,  // the first N entries differ (fingerprint)
  };

  void load(SaveBinding binding);  // a save was loaded: all of its backlog is catch-up, and its
                                   // held entries are due
  const SaveBinding& binding() const { return binding_; }
  SaveBinding& binding() { return binding_; }

  // The server's list, as for ItemLedger. A list replaced in full (on connect) is backlog for
  // this save (catch-up); entries appended later are live.
  void on_connected();
  ItemLedger::Result on_received(int64_t index, std::span<const Item> items);
  void reset_session();                           // a different room or slot
  void use_cached_list(std::vector<Item> items);  // offline: the list as last seen (not live)
  void use_live_list(const ItemLedger& ledger);   // the session's list, for this save's slot
  const ItemLedger& ledger() const { return ledger_; }

  Verdict verify() const;

  // Up to `max` items: own-world finds first (Found), then due held entries (Retry), then new
  // entries from N (CatchUp or Live, never mixed). Server entries need a live list that passes
  // verify(). Before that, server entries matching pickup grants are applied silently (see
  // absorbed()).
  ItemBatch take(size_t max);
  // Items not offered yet plus due held ones and finds.
  size_t pending() const;

  // The game applied entry `index`: the next new one (index == N), or a held one.
  bool mark_applied(int64_t index);
  // The game can't apply entry `index` now: the next new one (it is held and N moves on, so
  // later items keep flowing), or a held one (its reason is updated; due again on retry).
  bool mark_held(int64_t index, HoldKind kind, std::string reason);
  // Offer every held entry again (at a safe point the game chooses).
  void retry_held();

  // Own-world grants at pickup. A check at `location`, whose scouted item `item` goes to
  // `receiver`: if that is this save's slot, the save doesn't have the item yet and the server's
  // list is known (live or cached), the item is offered as a Found item. Returns true if so.
  bool found(int64_t location, int64_t item, int receiver, unsigned flags);
  // The game granted a Found item: it is recorded in the save's pickups.
  bool mark_found(int64_t location);
  // Server entries applied silently because they matched a pickup grant, since the last call.
  std::vector<Item> take_absorbed();
  std::vector<std::string> take_warnings();

 private:
  bool advance(int64_t index);  // N == index: fingerprint it and move N on
  void absorb();                // apply server entries at N that match pickup grants
  bool has_own_entry_below_n(int64_t location) const;

  SaveBinding binding_;
  ItemLedger ledger_;
  size_t catch_up_end_ = 0;  // entries before this index are backlog
  std::set<int64_t> due_;    // held entries to offer again
  std::vector<Item> found_;  // own-world finds to offer (index -1)
  std::vector<Item> absorbed_;
  std::vector<std::string> warnings_;
  mutable uint64_t verified_generation_ = ~0ull;
  mutable int64_t verified_count_ = -1;
  mutable Verdict verified_ = Verdict::Unknown;
};

}  // namespace gml::archipelago
