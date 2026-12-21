#include <apc/items.hpp>

#include "check.hpp"

using apc::Item;
using apc::ItemBatch;
using apc::ItemLedger;
using apc::SaveBinding;

namespace {

// Items as a ReceivedItems packet starting at `index` carries them.
std::vector<Item> packet(int64_t index, std::vector<int64_t> ids) {
  std::vector<Item> out;
  for (auto id : ids) out.push_back({index++, id, 100 + id, 1, 0});
  return out;
}

// What the game would do: apply batches of up to `budget`, confirm each.
struct FakeGame {
  SaveBinding save;
  std::vector<Item> inventory;
  int catch_up_batches = 0, live_batches = 0;

  void tick(const ItemLedger& ledger, size_t budget) {
    auto batch = ledger.take(save.applied_count, budget);
    if (batch.items.empty()) return;
    (batch.mode == ItemBatch::Mode::CatchUp ? catch_up_batches : live_batches)++;
    for (const auto& item : batch.items) inventory.push_back(item);
    save.applied_count += static_cast<int64_t>(batch.items.size());
  }
};

}  // namespace

TEST(ledger_index_zero_replaces_the_list) {
  ItemLedger l;
  l.on_connected();
  l.on_received(0, packet(0, {1, 2, 3}));
  CHECK(l.items().size() == 3);
  l.on_received(0, packet(0, {7, 8}));
  CHECK(l.items().size() == 2 && l.items()[0].item == 7);
}

TEST(ledger_appends_and_skips_overlap) {
  ItemLedger l;
  l.on_connected();
  l.on_received(0, packet(0, {1, 2}));
  CHECK(l.on_received(2, packet(2, {3})) == ItemLedger::Result::Applied);
  CHECK(l.items().size() == 3);
  // a packet overlapping what we have: only its new tail counts
  CHECK(l.on_received(1, packet(1, {2, 3, 4})) == ItemLedger::Result::Applied);
  CHECK(l.items().size() == 4 && l.items()[3].item == 4 && l.items()[3].index == 3);
}

TEST(ledger_gap_needs_sync) {
  ItemLedger l;
  CHECK(l.on_received(3, packet(3, {1})) == ItemLedger::Result::NeedSync);  // list not known
  l.on_connected();
  l.on_received(0, packet(0, {1}));
  CHECK(l.on_received(5, packet(5, {9})) == ItemLedger::Result::NeedSync);
  CHECK(l.items().size() == 1);
}

TEST(ledger_never_dedupes_identical_items) {
  ItemLedger l;
  l.on_connected();
  std::vector<Item> same(5, Item{0, 42, -1, 0, 0});
  for (int64_t i = 0; i < 5; ++i) same[static_cast<size_t>(i)].index = i;
  l.on_received(0, same);
  CHECK(l.pending(0).size() == 5);
  l.on_received(5, std::vector<Item>{Item{5, 42, -1, 0, 0}});
  CHECK(l.pending(0).size() == 6);
}

TEST(ledger_replays_from_applied_count) {
  ItemLedger l;
  CHECK(l.pending(0).empty());  // nothing until the list is known
  l.on_connected();
  CHECK(l.pending(0).empty() && !l.rolled_back(0));
  l.on_received(0, packet(0, {1, 2, 3, 4}));
  CHECK(l.pending(0).size() == 4);  // a new save gets everything
  CHECK(l.pending(3).size() == 1 && l.pending(3)[0].index == 3);
  CHECK(l.pending(1).size() == 3);  // an older save gets more again
  CHECK(l.pending(4).empty() && !l.rolled_back(4));
}

TEST(ledger_detects_rollback) {
  ItemLedger l;
  l.on_connected();
  l.on_received(0, packet(0, {1, 2}));
  CHECK(l.rolled_back(5));
  CHECK(l.pending(5).empty());
  CHECK(l.take(5, 100).items.empty());
}

TEST(ledger_batches_stop_where_catch_up_ends) {
  ItemLedger l;
  l.on_connected();
  l.on_received(0, packet(0, {1, 2, 3}));
  l.on_received(3, packet(3, {4, 5}));  // live
  auto b = l.take(1, 100);
  CHECK(b.mode == ItemBatch::Mode::CatchUp && b.items.size() == 2 && b.remaining == 2);
  b = l.take(3, 100);
  CHECK(b.mode == ItemBatch::Mode::Live && b.items.size() == 2 && b.remaining == 0);
  l.mark_catch_up();  // a save was loaded: all of it is backlog now
  CHECK(l.take(3, 100).mode == ItemBatch::Mode::CatchUp);
}

TEST(ledger_replays_ten_thousand_items_on_a_budget) {
  const size_t total = 12'000, budget = 256;
  ItemLedger l;
  l.on_connected();
  std::vector<int64_t> ids;
  for (size_t i = 0; i < total; ++i) ids.push_back(static_cast<int64_t>(i % 7));
  l.on_received(0, packet(0, ids));

  FakeGame game;
  int ticks = 0;
  while (game.save.applied_count < static_cast<int64_t>(total) && ticks < 1000) {
    game.tick(l, budget);
    ++ticks;
    // live items arrive while the backlog is still being applied
    if (ticks == 10)
      l.on_received(static_cast<int64_t>(total), packet(static_cast<int64_t>(total), {99, 98}));
  }
  CHECK(ticks == static_cast<int>((total + budget - 1) / budget));
  CHECK(game.catch_up_batches == ticks);
  game.tick(l, budget);
  CHECK(game.live_batches == 1);
  CHECK(game.inventory.size() == total + 2);
  bool in_order = true;
  for (size_t i = 0; i < game.inventory.size(); ++i) {
    in_order = in_order && game.inventory[i].index == static_cast<int64_t>(i);
  }
  CHECK(in_order);
  CHECK(game.inventory[total].item == 99);

  // a crash mid-batch: the save rolls back, the same items are offered again
  SaveBinding saved{"1", 1, "P", 5000};
  auto again = l.take(saved.applied_count, budget);
  CHECK(again.items.front().index == 5000 && again.items.size() == budget);
}

TEST(count_by_item_keeps_first_appearance_order) {
  auto items = packet(0, {5, 3, 5, 5, 9, 3});
  auto counts = apc::count_by_item(items);
  CHECK(counts == (std::vector<std::pair<int64_t, int64_t>>{{5, 3}, {3, 2}, {9, 1}}));
}

TEST(binding_round_trips) {
  SaveBinding b{"38274619283746", 2, "Player One", 1234};
  auto text = b.encode();
  auto back = SaveBinding::decode(text);
  CHECK(back && back->seed == b.seed && back->slot == 2 && back->slot_name == "Player One" &&
        back->applied_count == 1234);
  SaveBinding fresh;
  auto f = SaveBinding::decode(fresh.encode());
  CHECK(f && !f->bound() && f->applied_count == 0);
  CHECK(!SaveBinding::decode("nonsense"));
  CHECK(!SaveBinding::decode("apc-binding 1 applied -3 slot 1 seed 1 name P"));
}
