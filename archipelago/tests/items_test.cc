// Copyright 2026 Kyle Bartz
// SPDX-License-Identifier: MIT

#include "gml/archipelago/items.h"

#include <cstddef>
#include <cstdint>
#include <utility>
#include <vector>

#include "doctest/doctest.h"

using gml::archipelago::HoldKind;
using gml::archipelago::Item;
using gml::archipelago::ItemBatch;
using gml::archipelago::ItemLedger;
using gml::archipelago::ItemTracker;
using gml::archipelago::SaveBinding;

namespace {

// Items as a ReceivedItems packet starting at `index` carries them.
std::vector<Item> Packet(int64_t index, const std::vector<int64_t>& ids) {
  std::vector<Item> out;
  out.reserve(ids.size());
  for (auto id : ids) {
    out.push_back({.index = index++, .item = id, .location = 100 + id, .player = 1, .flags = 0});
  }
  return out;
}

std::vector<int64_t> Ids(int64_t n) {
  constexpr int64_t kKinds = 7;
  std::vector<int64_t> out;
  out.reserve(static_cast<size_t>(n));
  for (int64_t i = 0; i < n; ++i) out.push_back(i % kKinds);
  return out;
}

// A tracker whose save is `binding`, connected to a server holding `list`.
ItemTracker Connected(SaveBinding binding, const std::vector<int64_t>& list) {
  ItemTracker t;
  t.Load(std::move(binding));
  t.OnConnected();
  if (!list.empty()) t.OnReceived(0, Packet(0, list));
  return t;
}

// What a save that applied the first n entries of `list` looks like.
SaveBinding SaveAfter(const std::vector<int64_t>& list, int64_t n) {
  SaveBinding b = SaveBinding::Create();
  b.seed = "1";
  b.slot = 1;
  b.slot_name = "P";

  auto items = Packet(0, list);
  for (int64_t i = 0; i < n; ++i) {
    b.fingerprint = gml::archipelago::FingerprintStep(b.fingerprint, items[static_cast<size_t>(i)]);
  }
  b.applied_count = n;
  return b;
}

}  // namespace

TEST_CASE("ledger_index_zero_replaces_the_list") {
  ItemLedger l;
  l.OnConnected();
  l.OnReceived(0, Packet(0, {1, 2, 3}));
  CHECK_EQ(l.Items().size(), 3);

  l.OnReceived(0, Packet(0, {7, 8}));
  REQUIRE(l.Items().size() == 2);
  CHECK_EQ(l.Items()[0].item, 7);
}

TEST_CASE("ledger_appends_and_skips_overlap") {
  ItemLedger l;
  l.OnConnected();
  l.OnReceived(0, Packet(0, {1, 2}));

  CHECK(l.OnReceived(2, Packet(2, {3})) == ItemLedger::Result::kApplied);
  CHECK(l.OnReceived(1, Packet(1, {2, 3, 4})) == ItemLedger::Result::kApplied);
  CHECK((l.Items().size() == 4 && l.Items()[3].item == 4 && l.Items()[3].index == 3));
}

TEST_CASE("ledger_gap_needs_sync") {
  ItemLedger l;
  CHECK(l.OnReceived(3, Packet(3, {1})) == ItemLedger::Result::kNeedSync);  // list not known

  l.OnConnected();
  l.OnReceived(0, Packet(0, {1}));
  CHECK(l.OnReceived(5, Packet(5, {9})) == ItemLedger::Result::kNeedSync);
  CHECK_EQ(l.Items().size(), 1);
}

TEST_CASE("tracker_never_dedupes_identical_items") {
  auto t = Connected(SaveAfter({}, 0), {42, 42, 42, 42, 42});
  CHECK_EQ(t.Pending(), 5);
  CHECK_EQ(t.Take(100).items.size(), 5);
}

TEST_CASE("tracker_replays_from_applied_count") {
  std::vector<int64_t> const list{1, 2, 3, 4};
  ItemTracker none;
  none.Load(SaveAfter(list, 0));
  CHECK(none.Take(10).items.empty());  // nothing until the list is known

  auto fresh = Connected(SaveAfter(list, 0), list);
  CHECK_EQ(fresh.Take(10).items.size(), 4);  // a new save gets everything

  auto later = Connected(SaveAfter(list, 3), list);
  auto b = later.Take(10);
  CHECK((b.items.size() == 1 && b.items[0].index == 3 && b.mode == ItemBatch::Mode::kCatchUp));

  auto older = Connected(SaveAfter(list, 1), list);
  CHECK_EQ(older.Take(10).items.size(), 3);  // an older save gets more again
}

TEST_CASE("tracker_detects_shorter_and_different_lists") {
  std::vector<int64_t> const list{1, 2, 3, 4};
  auto shorter = Connected(SaveAfter(list, 4), {1, 2});
  CHECK(shorter.Verify() == ItemTracker::Verdict::kShorter);
  CHECK(shorter.Take(10).items.empty());
  CHECK_EQ(shorter.Pending(), 0);

  // same length, other entries: a regenerated or re-hosted room
  auto different = Connected(SaveAfter(list, 3), {1, 2, 9, 4, 5});
  CHECK(different.Verify() == ItemTracker::Verdict::kDifferent);
  CHECK(different.Take(10).items.empty());
  CHECK(!different.MarkApplied(3));

  // the same prefix with more appended is fine
  auto longer = Connected(SaveAfter(list, 3), {1, 2, 3, 4, 5, 6});
  CHECK((longer.Verify() == ItemTracker::Verdict::kOk && longer.Pending() == 3));
}

TEST_CASE("tracker_batches_stop_where_catch_up_ends") {
  auto t = Connected(SaveAfter({}, 0), {1, 2, 3});
  t.OnReceived(3, Packet(3, {4, 5}));  // live

  CHECK(t.MarkApplied(0));
  auto b = t.Take(100);
  CHECK((b.mode == ItemBatch::Mode::kCatchUp && b.items.size() == 2 && b.remaining == 2));

  CHECK((t.MarkApplied(1) && t.MarkApplied(2)));
  b = t.Take(100);
  CHECK((b.mode == ItemBatch::Mode::kLive && b.items.size() == 2 && b.remaining == 0));

  t.Load(t.Binding());  // a save was loaded: all of it is backlog now
  CHECK(t.Take(100).mode == ItemBatch::Mode::kCatchUp);
}

TEST_CASE("tracker_applies_in_order_only") {
  auto t = Connected(SaveAfter({}, 0), {1, 2, 3});
  CHECK(!t.MarkApplied(1));  // not the next one
  CHECK((t.MarkApplied(0) && t.MarkApplied(1)));
  CHECK(!t.MarkApplied(1));  // already applied
  CHECK((t.Binding().applied_count == 2 && t.Binding().Received(1) && !t.Binding().Received(2)));
}

TEST_CASE("tracker_held_item_doesnt_block_later_ones") {
  const int64_t total = 12'000;
  const size_t budget = 256;
  auto t = Connected(SaveAfter({}, 0), Ids(total));

  // the very first item can't be applied (say, its inventory slot is full)
  auto first = t.Take(budget);
  CHECK_EQ(first.items.front().index, 0);
  CHECK(t.MarkHeld(0, HoldKind::kTemporary, "inventory full"));
  for (size_t i = 1; i < first.items.size(); ++i) CHECK(t.MarkApplied(first.items[i].index));

  int ticks = 1;
  std::vector<int64_t> order;
  while ((t.Pending() != 0U) && ticks < 1000) {
    auto batch = t.Take(budget);
    CHECK(batch.mode == ItemBatch::Mode::kCatchUp);
    for (const auto& item : batch.items) {
      order.push_back(item.index);
      CHECK(t.MarkApplied(item.index));
    }
    ++ticks;
  }

  CHECK(t.Binding().applied_count == total);
  CHECK(order.size() == static_cast<size_t>(total) - first.items.size());
  bool in_order = true;
  for (size_t i = 0; i < order.size(); ++i) {
    in_order = in_order && std::cmp_equal(order[i], first.items.size() + i);
  }
  CHECK(in_order);
  CHECK((t.Binding().held.size() == 1 && t.Binding().held[0].reason == "inventory full"));
  CHECK((!t.Binding().Received(0) && t.Binding().Received(1) && t.Binding().Received(total - 1)));

  // a safe point: retry it, and this time it works
  t.RetryHeld();
  auto retry = t.Take(budget);
  CHECK((retry.mode == ItemBatch::Mode::kRetry && retry.items.size() == 1 &&
         retry.items[0].index == 0));
  CHECK(t.MarkApplied(0));
  CHECK((t.Binding().held.empty() && t.Binding().Received(0) && t.Pending() == 0));
}

TEST_CASE("tracker_retries_held_items_next_session") {
  auto t = Connected(SaveAfter({}, 0), {1, 2, 3});
  CHECK(t.MarkHeld(0, HoldKind::kUnsupported, "unknown item"));
  CHECK((t.MarkApplied(1) && t.MarkApplied(2)));
  CHECK(t.Take(10).items.empty());  // held, not due: nothing to offer

  // still held when retried and failing again: its reason is updated, not duplicated
  t.RetryHeld();
  CHECK(t.MarkHeld(0, HoldKind::kTemporary, "still no room"));
  CHECK((t.Binding().held.size() == 1 && t.Binding().held[0].kind == HoldKind::kTemporary));

  // the save is written and loaded by an updated mod: the held entry is offered first
  auto saved = SaveBinding::Decode(t.Binding().Encode());
  REQUIRE(saved);
  REQUIRE(saved->held.size() == 1);
  CHECK_EQ(saved->held[0].reason, "still no room");

  ItemTracker next = Connected(*saved, {1, 2, 3, 4});
  auto b = next.Take(10);
  CHECK((b.mode == ItemBatch::Mode::kRetry && b.items.size() == 1 && b.items[0].item == 1));
  CHECK(next.MarkApplied(0));
  b = next.Take(10);
  CHECK((b.mode == ItemBatch::Mode::kCatchUp && b.items.size() == 1 && b.items[0].index == 3));
}

TEST_CASE("tracker_crash_mid_batch_replays_from_the_save") {
  std::vector<int64_t> const list = Ids(1000);
  auto saved = SaveAfter(list, 500);
  auto t = Connected(saved, list);
  for (int64_t i = 500; i < 700; ++i) CHECK(t.MarkApplied(i));

  // crash: nothing was saved, the save still says 500
  auto again = Connected(saved, list);
  CHECK_EQ(again.Take(64).items.front().index, 500);
}

TEST_CASE("binding_round_trips") {
  SaveBinding b = SaveBinding::Create();
  CHECK((b.save_id.size() == 16 && !b.Bound()));
  b.seed = "38274619283746";
  b.slot = 2;
  b.slot_name = "Player One";
  b.applied_count = 1234;
  b.fingerprint = 0xfedcba9876543210ULL;
  b.held = {{.index = 3, .kind = HoldKind::kTemporary, .reason = "no room: 100%"},
            {.index = 77, .kind = HoldKind::kUnsupported, .reason = ""}};

  auto back = SaveBinding::Decode(b.Encode());
  REQUIRE(back);
  CHECK((back->save_id == b.save_id && back->seed == b.seed && back->slot == 2 &&
         back->slot_name == "Player One" && back->applied_count == 1234 &&
         back->fingerprint == b.fingerprint && back->held.size() == 2 &&
         back->held[0].reason == "no room: 100%" && back->held[1].kind == HoldKind::kUnsupported));
  CHECK((back->Received(2) && !back->Received(3) && !back->Received(1234)));

  SaveBinding odd = SaveBinding::Create();
  odd.seed = "seed with spaces";  // escaped
  odd.slot = 1;
  auto o = SaveBinding::Decode(odd.Encode());
  CHECK((o && o->seed == "seed with spaces"));

  auto fresh = SaveBinding::Decode(SaveBinding::Create().Encode());
  CHECK((fresh && !fresh->Bound() && fresh->applied_count == 0 && !fresh->save_id.empty()));

  CHECK(!SaveBinding::Decode("nonsense"));
  CHECK(
      !SaveBinding::Decode("archipelago-save 1 id x applied 1 fp 0 slot 1 seed 1 held 1 5:t:- "
                           "pickups 0 name P"));  // held
                                                  // >=
                                                  // N
  CHECK(!SaveBinding::Decode(
      "archipelago-save 1 id x applied 1 fp 0 slot 1 seed 1 held 0 name P"));  // no pickups list

  SaveBinding p = SaveBinding::Create();
  p.seed = "1";
  p.slot = 1;
  p.pickups = {{.player = 1, .location = 500, .item = 9}, {.player = 4, .location = -7, .item = 3}};

  auto pb = SaveBinding::Decode(p.Encode());
  REQUIRE(pb);
  CHECK((pb->pickups.size() == 2 && pb->pickups[1].player == 4 && pb->pickups[1].location == -7 &&
         pb->pickups[1].item == 3));
  CHECK((pb->PickedUp(1, 500) && !pb->PickedUp(2, 500) && !pb->PickedUp(1, 9)));
}

// ---------------------------------------------------------------- own-world grants at pickup

namespace {

// The server's entry for an own-world item found at `location` by slot 1 (the save's slot).
Item Own(int64_t index, int64_t item, int64_t location) {
  return {.index = index, .item = item, .location = location, .player = 1, .flags = 0};
}

}  // namespace

TEST_CASE("pickup_is_granted_once_and_the_server_entry_is_absorbed") {
  auto t = Connected(SaveAfter({1, 2}, 2), {1, 2});
  CHECK(t.Found(500, 9, 1, 1));
  CHECK(!t.Found(500, 9, 1, 1));  // already offered
  CHECK_EQ(t.Pending(), 1);

  auto b = t.Take(10);
  CHECK((b.mode == ItemBatch::Mode::kFound && b.items.size() == 1 && b.items[0].index == -1 &&
         b.items[0].item == 9 && b.items[0].location == 500 && b.items[0].flags == 1));

  CHECK((t.MarkFound(500) && !t.MarkFound(500)));
  CHECK_EQ(t.Binding().pickups.size(), 1);
  CHECK(!t.Found(500, 9, 1, 0));  // in the save's list: never granted twice

  std::vector<Item> entry{Own(2, 9, 500)};
  t.OnReceived(2, entry);

  CHECK(t.Take(10).items.empty());  // applied silently: no new item
  CHECK((t.Binding().applied_count == 3 && t.Binding().Received(2) && t.Binding().pickups.empty()));
  auto absorbed = t.TakeAbsorbed();
  CHECK((absorbed.size() == 1 && absorbed[0].index == 2 && absorbed[0].location == 500));
  CHECK((t.TakeAbsorbed().empty() && t.TakeWarnings().empty()));
  CHECK_EQ(t.Pending(), 0);
  CHECK(!t.Found(500, 9, 1, 0));  // the save has the server's entry now
}

TEST_CASE("pickup_only_for_this_exact_slot_and_a_bound_save_with_a_list") {
  auto t = Connected(SaveAfter({1}, 1), {1});
  CHECK(!t.Found(600, 9, 2, 0));   // another player's item
  CHECK(!t.Found(601, 9, 77, 0));  // an item-link group's
  CHECK(t.Found(602, 9, 1, 0));

  ItemTracker unbound;
  unbound.Load(SaveBinding::Create());
  unbound.OnConnected();
  CHECK((!unbound.Found(600, 9, -1, 0) && !unbound.Found(600, 9, 1, 0)));

  ItemTracker no_list;  // never connected, no cached list: wait for the server
  no_list.Load(SaveAfter({1}, 1));
  CHECK(!no_list.Found(600, 9, 1, 0));

  ItemTracker other_list;  // a list that isn't this save's (rolled back): wait
  other_list.Load(SaveAfter({1, 2}, 2));
  other_list.UseCachedList(Packet(0, {7}));
  CHECK(!other_list.Found(600, 9, 1, 0));
}

TEST_CASE("pickup_not_granted_when_the_save_has_the_server_entry") {
  std::vector<Item> list = Packet(0, {1});
  list.push_back(Own(1, 9, 500));

  ItemTracker t;
  auto b = SaveAfter({1}, 1);
  b.fingerprint = gml::archipelago::FingerprintStep(b.fingerprint, list[1]);
  b.applied_count = 2;
  t.Load(b);
  t.UseCachedList(list);

  CHECK(!t.Found(500, 9, 1, 0));
  CHECK(t.Found(501, 9, 1, 0));
}

TEST_CASE("pickup_offline_with_the_cached_list") {
  ItemTracker t;
  t.Load(SaveAfter({1, 2, 3}, 2));
  t.UseCachedList(Packet(0, {1, 2, 3}));

  CHECK(t.Found(500, 9, 1, 0));
  auto b = t.Take(10);
  CHECK((b.mode == ItemBatch::Mode::kFound && b.items.size() == 1));  // the cached entry 2 waits
  CHECK(t.MarkFound(500));

  CHECK((t.Take(10).items.empty() && t.Pending() == 0));
  CHECK(!t.MarkApplied(2));  // a cached list isn't live
  CHECK_EQ(t.Binding().applied_count, 2);

  // connecting later: the server's list has entry 2 and the pickup's entry
  t.OnConnected();
  std::vector<Item> list = Packet(0, {1, 2, 3});
  list.push_back(Own(3, 9, 500));
  t.OnReceived(0, list);

  b = t.Take(10);
  CHECK((b.mode == ItemBatch::Mode::kCatchUp && b.items.size() == 1 && b.items[0].index == 2));
  CHECK(t.MarkApplied(2));
  CHECK((t.Take(10).items.empty() && t.Binding().applied_count == 4));
  CHECK_EQ(t.TakeAbsorbed().size(), 1);
}

TEST_CASE("pickup_found_but_not_granted_gives_way_to_the_server_entry") {
  auto t = Connected(SaveAfter({1}, 1), {1});
  CHECK(t.Found(500, 9, 1, 0));

  std::vector<Item> entry{Own(1, 9, 500)};
  t.OnReceived(1, entry);  // the server was quicker than the game

  auto b = t.Take(10);
  CHECK((b.mode == ItemBatch::Mode::kLive && b.items.size() == 1 && b.items[0].index == 1));
  CHECK(!t.MarkFound(500));
  CHECK((t.MarkApplied(1) && t.Binding().pickups.empty() && t.Pending() == 0));
}

TEST_CASE("pickup_with_another_item_on_the_server_grants_both_and_warns") {
  auto t = Connected(SaveAfter({1}, 1), {1});
  CHECK(t.Found(500, 9, 1, 0));
  t.Take(10);
  CHECK(t.MarkFound(500));

  std::vector<Item> entry{Own(1, 8, 500)};
  t.OnReceived(1, entry);

  auto b = t.Take(10);
  CHECK((b.items.size() == 1 && b.items[0].item == 8));  // never dropped
  CHECK((t.TakeWarnings().size() == 1 && t.TakeAbsorbed().empty()));
  CHECK(t.Binding().pickups.empty());
  CHECK(t.MarkApplied(1));
}

TEST_CASE("pickup_entry_inside_a_batch_is_absorbed_in_order") {
  auto saved = SaveAfter({1, 2}, 1);
  saved.pickups = {{.player = 1, .location = 500, .item = 9}};
  std::vector<Item> list = Packet(0, {1, 2});
  list.push_back(Own(2, 9, 500));
  auto more = Packet(3, {3});
  list.insert(list.end(), more.begin(), more.end());

  ItemTracker t;
  t.Load(saved);
  t.OnConnected();
  t.OnReceived(0, list);

  auto b = t.Take(100);
  CHECK((b.items.size() == 1 && b.items[0].index == 1));  // stops before the pickup's entry
  CHECK(t.MarkApplied(1));

  b = t.Take(100);
  CHECK((b.items.size() == 1 && b.items[0].index == 3));
  CHECK((t.Binding().applied_count == 3 && t.Binding().pickups.empty()));
  CHECK(t.MarkApplied(3));
}

TEST_CASE("pickup_rollback_to_an_older_save_gets_the_item_again") {
  // The older save has neither the grant nor the pickup record: the server's entry is a new item.
  std::vector<Item> list = Packet(0, {1});
  list.push_back(Own(1, 9, 500));

  ItemTracker t;
  t.Load(SaveAfter({1}, 1));
  t.OnConnected();
  t.OnReceived(0, list);

  auto b = t.Take(10);
  CHECK((b.items.size() == 1 && b.items[0].item == 9));
  CHECK(t.TakeAbsorbed().empty());
}

TEST_CASE("pickup_whose_log_line_was_deleted_stays_recorded") {
  // The server never sends the entry: the record stays and still prevents a second grant.
  auto t = Connected(SaveAfter({1}, 1), {1});
  CHECK(t.Found(500, 9, 1, 0));
  t.Take(10);
  CHECK(t.MarkFound(500));

  auto saved = SaveBinding::Decode(t.Binding().Encode());
  REQUIRE(saved);
  auto again = Connected(*saved, {1});
  CHECK(!again.Found(500, 9, 1, 0));
  CHECK((again.Take(10).items.empty() && again.Binding().pickups.size() == 1));
}

// ---------------------------------------------------------------- server rollback and re-sync

using gml::archipelago::PlanResync;
using gml::archipelago::ResyncPreview;

namespace {

Item Entry(int64_t index, int64_t item, int64_t location, int player) {
  return {.index = index, .item = item, .location = location, .player = player, .flags = 0};
}

// A save that applied all of `items`.
SaveBinding AppliedAll(const std::vector<Item>& items) {
  SaveBinding b = SaveBinding::Create();
  b.seed = "1";
  b.slot = 1;
  b.applied_count = static_cast<int64_t>(items.size());
  b.fingerprint = gml::archipelago::Fingerprint(items);
  return b;
}

}  // namespace

TEST_CASE("rolled_back_list_stops_every_item") {
  auto t = Connected(SaveAfter({1, 2, 3}, 3), {1, 9});
  CHECK(t.RolledBack());
  CHECK((t.Take(10).items.empty() && t.Pending() == 0));
  CHECK(!t.Found(500, 9, 1, 0));
  CHECK(!t.MarkApplied(2));
}

TEST_CASE("resync_matches_by_identity_with_duplicates") {
  // Two copies of item 7 from different locations, and two identical starting items.
  std::vector<Item> old{Entry(0, 5, -2, 0), Entry(1, 5, -2, 0), Entry(2, 7, 100, 2),
                        Entry(3, 7, 101, 3), Entry(4, 9, 200, 1)};
  auto save = AppliedAll(old);
  // Restored from an older backup, then the checks were sent again, in another order, and one
  // new item came.
  std::vector<Item> server{Entry(0, 5, -2, 0),  Entry(1, 5, -2, 0),  Entry(2, 7, 101, 3),
                           Entry(3, 9, 200, 1), Entry(4, 7, 100, 2), Entry(5, 8, 300, 2)};

  auto plan = PlanResync(save, old, server);
  auto& p = plan.preview;
  CHECK(p.status == ResyncPreview::Status::kAvailable);
  CHECK((p.matched.size() == 3 && p.to_grant.size() == 1 && p.to_grant[0].index == 5));
  CHECK((p.kept.empty() && p.unmatched.empty() && p.warnings.empty()));
  CHECK((plan.binding.applied_count == 6 &&
         plan.binding.fingerprint == gml::archipelago::Fingerprint(server)));
  CHECK((plan.binding.held.size() == 1 && plan.binding.held[0].index == 5));

  // committed: the save matches the server again, and only the new item is offered
  ItemTracker t;
  t.Load(save);
  t.OnConnected();
  t.OnReceived(0, server);
  CHECK(t.RolledBack());

  t.Load(plan.binding);
  CHECK(!t.RolledBack());

  auto b = t.Take(10);
  CHECK((b.mode == ItemBatch::Mode::kRetry && b.items.size() == 1 && b.items[0].item == 8));
  CHECK((t.MarkApplied(5) && t.Pending() == 0 && t.Binding().held.empty()));
}

TEST_CASE("resync_reports_starting_inventory_differences_without_guessing") {
  std::vector<Item> old{Entry(0, 5, -2, 0), Entry(1, 5, -2, 0), Entry(2, 7, 100, 2)};
  auto save = AppliedAll(old);
  // One starting item fewer, an admin /send of item 6, and the real item.
  std::vector<Item> server{Entry(0, 5, -2, 0), Entry(1, 6, -1, 0), Entry(2, 7, 100, 2)};

  auto plan = PlanResync(save, old, server);
  auto& p = plan.preview;
  CHECK(p.status == ResyncPreview::Status::kAvailable);
  CHECK((p.matched.size() == 1 && p.to_grant.empty()));  // item 6 is not granted: reported only
  CHECK_EQ(p.unmatched.size(), 2);
  CHECK((p.unmatched[0].item == 5 && p.unmatched[0].save == 2 && p.unmatched[0].server == 1));
  CHECK((p.unmatched[1].item == 6 && p.unmatched[1].save == 0 && p.unmatched[1].server == 1));
  CHECK_EQ(plan.binding.applied_count, 3);
}

TEST_CASE("resync_keeps_items_the_server_doesnt_have_yet") {
  std::vector<Item> old{Entry(0, 7, 100, 2), Entry(1, 9, 200, 1)};
  auto save = AppliedAll(old);
  std::vector<Item> server{Entry(0, 7, 100, 2)};  // 9@200 not re-sent yet

  auto plan = PlanResync(save, old, server);
  CHECK((plan.preview.kept.size() == 1 && plan.preview.kept[0].location == 200));
  CHECK((plan.binding.pickups.size() == 1 && plan.binding.pickups[0].player == 1 &&
         plan.binding.pickups[0].item == 9));

  ItemTracker t;
  t.Load(save);
  t.OnConnected();
  t.OnReceived(0, server);
  t.Load(plan.binding);

  std::vector<Item> resent{Entry(1, 9, 200, 1)};
  t.OnReceived(1, resent);          // the check is sent again: the server's entry comes
  CHECK(t.Take(10).items.empty());  // applied silently, not given twice
  CHECK((t.TakeAbsorbed().size() == 1 && t.Binding().applied_count == 2 &&
         t.Binding().pickups.empty()));
}

TEST_CASE("resync_gives_held_items_again_with_their_reasons") {
  std::vector<Item> old{Entry(0, 5, -2, 0), Entry(1, 7, 100, 2), Entry(2, 8, 101, 2)};
  auto save = AppliedAll(old);
  save.held = {{.index = 0, .kind = HoldKind::kTemporary, .reason = "no room"},
               {.index = 1, .kind = HoldKind::kUnsupported, .reason = "unknown item"}};
  std::vector<Item> server{Entry(0, 8, 101, 2), Entry(1, 7, 100, 2), Entry(2, 5, -2, 0),
                           Entry(3, 6, 102, 2)};

  auto plan = PlanResync(save, old, server);
  auto& p = plan.preview;
  CHECK((p.matched.size() == 1 && p.matched[0].item == 8));
  CHECK((p.to_grant.size() == 3 && p.unmatched.empty()));

  const auto& held = plan.binding.held;
  CHECK_EQ(held.size(), 3);
  CHECK((held[0].index == 1 && held[0].kind == HoldKind::kUnsupported &&
         held[0].reason == "unknown item"));
  CHECK((held[1].index == 2 && held[1].reason == "no room"));
  CHECK((held[2].index == 3 && held[2].kind == HoldKind::kTemporary));
}

TEST_CASE("resync_with_another_item_at_a_location_grants_and_warns") {
  std::vector<Item> old{Entry(0, 7, 100, 2)};
  auto save = AppliedAll(old);
  std::vector<Item> server{Entry(0, 4, 100, 2)};
  auto plan = PlanResync(save, old, server);
  CHECK((plan.preview.to_grant.size() == 1 && plan.preview.warnings.size() == 1));
}

TEST_CASE("resync_needs_the_old_list") {
  std::vector<Item> old{Entry(0, 7, 100, 2), Entry(1, 9, 200, 1)};
  auto save = AppliedAll(old);
  std::vector<Item> server{Entry(0, 9, 200, 1)};

  CHECK(PlanResync(save, {}, server).preview.status == ResyncPreview::Status::kUnavailable);
  std::vector<Item> other{Entry(0, 7, 100, 2), Entry(1, 9, 201, 1)};  // damaged or another list
  CHECK(PlanResync(save, other, server).preview.status == ResyncPreview::Status::kUnavailable);
  std::vector<Item> part{Entry(0, 7, 100, 2)};  // cut short
  CHECK(PlanResync(save, part, server).preview.status == ResyncPreview::Status::kUnavailable);
  CHECK(PlanResync(save, old, old).preview.status == ResyncPreview::Status::kNotNeeded);
}

TEST_CASE("pending_doesnt_count_a_find_twice") {
  auto t = Connected(SaveAfter({1}, 1), {1});
  CHECK((t.Found(500, 9, 1, 0) && t.Pending() == 1));
  std::vector<Item> entry{Own(1, 9, 500)};
  t.OnReceived(1, entry);
  CHECK_EQ(t.Pending(), 1);
}

// ---------------------------------------------------------------- the game gave the item itself

TEST_CASE("game_given_item_is_recorded_and_never_offered") {
  auto t = Connected(SaveAfter({1, 2}, 2), {1, 2});
  CHECK(t.GivenByGame(500, 9));
  CHECK((t.Take(10).items.empty() && t.Pending() == 0));  // nothing to give
  CHECK((t.Binding().pickups.size() == 1 && t.Binding().pickups[0].item == 9));
  CHECK(!t.Found(500, 9, 1, 0));  // a later grant attempt (at load) is left out too

  std::vector<Item> entry{Own(2, 9, 500)};
  t.OnReceived(2, entry);
  CHECK(t.Take(10).items.empty());  // the server's entry is applied silently
  CHECK((t.Binding().applied_count == 3 && t.Binding().pickups.empty()));
  CHECK((t.TakeAbsorbed().size() == 1 && t.TakeWarnings().empty()));
}

TEST_CASE("game_given_item_replaces_a_find_not_granted_yet") {
  auto t = Connected(SaveAfter({1}, 1), {1});
  CHECK(t.Found(500, 9, 1, 0));
  CHECK(t.GivenByGame(500, 9));
  CHECK((t.Take(10).items.empty() && t.Pending() == 0));
}

TEST_CASE("game_given_item_unknown_matches_whatever_the_server_has") {
  auto t = Connected(SaveAfter({1}, 1), {1});
  CHECK(t.GivenByGame(500, 0));  // not scouted: the item isn't known

  std::vector<Item> entry{Own(1, 42, 500)};
  t.OnReceived(1, entry);
  CHECK((t.Take(10).items.empty() && t.Binding().applied_count == 2));
  CHECK(t.TakeWarnings().empty());
}

TEST_CASE("game_given_item_while_unbound_is_kept_for_the_slot") {
  ItemTracker t;
  t.Load(SaveBinding::Create());
  CHECK(t.GivenByGame(500, 0));
  CHECK((t.Binding().pickups.size() == 1 && t.Binding().pickups[0].player == -1));

  auto back = SaveBinding::Decode(t.Binding().Encode());
  CHECK((back && back->pickups.size() == 1 && back->pickups[0].player == -1));
}

TEST_CASE("game_given_item_the_save_already_has_is_not_recorded") {
  auto list = Packet(0, {1});
  list.push_back(Own(1, 9, 500));

  ItemTracker t;
  SaveBinding b = SaveBinding::Create();
  b.seed = "1";
  b.slot = 1;
  for (const auto& i : list) b.fingerprint = gml::archipelago::FingerprintStep(b.fingerprint, i);
  b.applied_count = 2;
  t.Load(b);
  t.OnConnected();
  t.OnReceived(0, list);

  CHECK((!t.GivenByGame(500, 9) && t.Binding().pickups.empty()));
}
