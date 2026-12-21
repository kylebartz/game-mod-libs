// Items: the save's binding to a slot, and the session's copy of the server's item list.
// See DESIGN.md ("Items come only from the server"). Pure logic: no I/O, no threads.
#pragma once

#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace apc {

// Stored by the game in its save, written together with it.
struct SaveBinding {
  std::string seed;  // empty: not bound yet (a new save)
  int slot = -1;
  std::string slot_name;
  int64_t applied_count = 0;  // entries of the slot's item list this save has applied

  bool bound() const { return !seed.empty(); }

  // One line of text, e.g. "apc-binding 1 applied 12 slot 2 seed 3827... name Player".
  std::string encode() const;
  static std::optional<SaveBinding> decode(std::string_view text);
};

struct Item {
  int64_t index = 0;  // position in the slot's item list: the item's identity
  int64_t item = 0;
  int64_t location = 0;  // where it was found: -1 cheat/admin, -2 starting inventory
  int player = 0;        // the slot that found it (0: the server)
  unsigned flags = 0;    // 1 progression, 2 useful, 4 trap
};

// A run of pending items handed to the game, all of one kind.
struct ItemBatch {
  enum class Mode {
    CatchUp,  // the backlog from applied_count, after connecting or loading a save: apply
              // silently and show one summary ("received N items")
    Live,     // arrived during play: worth a notification each
  };
  Mode mode = Mode::Live;
  std::vector<Item> items;  // in list order; items[0].index == applied_count
  size_t remaining = 0;     // pending after this batch (of either mode)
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
  // Everything in the list now is backlog (a save was just loaded).
  void mark_catch_up() { catch_up_end_ = items_.size(); }

  bool known() const { return known_; }
  const std::vector<Item>& items() const { return items_; }

  // What a save at `applied_count` still has to apply. Empty until the list is known, and when
  // the list is shorter than applied_count (see rolled_back()).
  std::span<const Item> pending(int64_t applied_count) const;
  // Up to `max` pending items, all CatchUp or all Live: a batch stops where the backlog ends.
  ItemBatch take(int64_t applied_count, size_t max) const;
  // The server's list is shorter than what the save has applied: the room was re-hosted without
  // its save. Nothing is offered in that case.
  bool rolled_back(int64_t applied_count) const;

 private:
  std::vector<Item> items_;
  bool known_ = false;
  size_t catch_up_end_ = 0;  // items before this index are backlog
};

}  // namespace apc
