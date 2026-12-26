// Copyright 2026 Kyle Bartz
// SPDX-License-Identifier: MIT

#include "gml/archipelago/items.h"

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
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

TEST_CASE("held_found_items_keep_later_deliveries_flowing") {
  auto t = Connected(SaveAfter({1, 2}, 2), {1, 2});
  REQUIRE(t.Found(500, 9, 1, 1));
  REQUIRE(t.Found(501, 9, 1, 2));

  auto batch = t.Take(2);
  REQUIRE_EQ(batch.items.size(), 2);
  CHECK_FALSE(t.MarkHeld(batch.items[0].index, HoldKind::kTemporary, "unsafe"));
  REQUIRE(t.MarkFoundHeld(500, HoldKind::kTemporary, "unsafe"));
  REQUIRE(t.MarkFoundHeld(501, HoldKind::kUnsupported, "another reason"));
  CHECK_EQ(t.Pending(), 0);

  std::vector<Item> later{Own(2, 9, 502)};
  t.OnReceived(2, later);
  batch = t.Take(2);
  REQUIRE_EQ(batch.items.size(), 1);
  CHECK_EQ(batch.items[0].location, 502);
  REQUIRE(t.MarkApplied(2));

  auto saved = SaveBinding::Decode(t.Binding().Encode());
  REQUIRE(saved);
  t.Load(*saved);
  batch = t.Take(2);
  REQUIRE_EQ(batch.items.size(), 2);
  CHECK(batch.mode == ItemBatch::Mode::kFound);
  CHECK_EQ(batch.items[0].location, 500);
  CHECK_EQ(batch.items[1].location, 501);
  CHECK_EQ(batch.items[1].flags, 2);
  REQUIRE(t.MarkFound(500));  // retry before receipt
  REQUIRE(t.MarkFoundHeld(501, HoldKind::kUnsupported, "-"));

  std::vector<Item> receipts{Own(3, 9, 500), Own(4, 9, 501), Own(5, 10, 503)};
  t.OnReceived(3, receipts);
  batch = t.Take(2);
  REQUIRE_EQ(batch.items.size(), 1);
  CHECK_EQ(batch.items[0].index, 5);
  CHECK(t.Binding().Received(3));
  CHECK_FALSE(t.Binding().Received(4));
  REQUIRE_EQ(t.Binding().held.size(), 1);
  CHECK_EQ(t.Binding().held[0].reason, "-");
  REQUIRE(t.MarkApplied(5));

  saved = SaveBinding::Decode(t.Binding().Encode());
  REQUIRE(saved);
  REQUIRE_EQ(saved->held.size(), 1);
  CHECK_EQ(saved->held[0].reason, "-");
  t.Load(*saved);
  t.RetryHeld();  // retry after receipt
  batch = t.Take(2);
  REQUIRE_EQ(batch.items.size(), 1);
  CHECK(batch.mode == ItemBatch::Mode::kRetry);
  CHECK_EQ(batch.items[0].location, 501);
  REQUIRE(t.MarkApplied(4));
  CHECK(t.Take(2).items.empty());
}

TEST_CASE("due_found_yields_to_its_receipt_behind_an_earlier_entry") {
  auto t = Connected(SaveAfter({1}, 1), {1});
  REQUIRE(t.Found(500, 9, 1, 1));
  REQUIRE_EQ(t.Take(1).items.size(), 1);
  REQUIRE(t.MarkFoundHeld(500, HoldKind::kTemporary, "unsafe"));
  t.RetryHeld();

  std::vector<Item> entries{Own(1, 12, 501), Own(2, 8, 500), Own(3, 10, 502)};
  t.OnReceived(1, entries);
  CHECK_EQ(t.Pending(), 3);
  auto batch = t.Take(3);
  REQUIRE_EQ(batch.items.size(), 1);
  CHECK_EQ(batch.items[0].index, 1);
  REQUIRE(t.MarkApplied(1));

  batch = t.Take(3);
  REQUIRE_EQ(batch.items.size(), 1);
  CHECK(batch.mode == ItemBatch::Mode::kRetry);
  CHECK_EQ(batch.items[0].index, 2);
  CHECK_EQ(batch.items[0].item, 8);
  CHECK_FALSE(t.Binding().Received(2));
  REQUIRE(t.MarkApplied(2));
  batch = t.Take(3);
  REQUIRE_EQ(batch.items.size(), 1);
  CHECK_EQ(batch.items[0].index, 3);
}

TEST_CASE("cached_receipt_blocks_a_held_found_retry_until_the_server_is_live") {
  auto t = Connected(SaveAfter({1}, 1), {1});
  REQUIRE(t.Found(500, 9, 1, 0));
  REQUIRE_EQ(t.Take(1).items.size(), 1);
  REQUIRE(t.MarkFoundHeld(500, HoldKind::kTemporary, "unsafe"));

  auto saved = SaveBinding::Decode(t.Binding().Encode());
  REQUIRE(saved);
  ItemTracker offline;
  offline.Load(*saved);
  auto list = Packet(0, {1});
  list.push_back(Own(1, 8, 500));
  offline.UseCachedList(list);
  CHECK_EQ(offline.Pending(), 0);
  CHECK(offline.Take(1).items.empty());

  offline.OnConnected();
  offline.OnReceived(0, list);
  auto batch = offline.Take(1);
  REQUIRE_EQ(batch.items.size(), 1);
  CHECK(batch.mode == ItemBatch::Mode::kRetry);
  CHECK_EQ(batch.items[0].item, 8);
  CHECK_EQ(offline.Binding().held.at(0).reason, "unsafe");
  REQUIRE(offline.MarkApplied(1));
  CHECK(offline.Take(1).items.empty());
}

TEST_CASE("held_found_waits_through_rollback_and_resync_matches_by_location") {
  auto t = Connected(SaveAfter({1, 2}, 2), {1, 2});
  REQUIRE(t.Found(500, 9, 1, 1));
  REQUIRE(t.Found(501, 9, 1, 2));
  REQUIRE_EQ(t.Take(2).items.size(), 2);
  REQUIRE(t.MarkFoundHeld(500, HoldKind::kTemporary, "wait"));
  REQUIRE(t.MarkFoundHeld(501, HoldKind::kUnsupported, "unsupported"));

  std::vector<Item> restored{Own(0, 8, 500)};
  t.OnReceived(0, restored);
  REQUIRE(t.RolledBack());
  t.RetryHeld();
  CHECK_EQ(t.Pending(), 0);
  CHECK(t.Take(2).items.empty());

  auto plan = gml::archipelago::PlanResync(t.Binding(), Packet(0, {1, 2}), restored);
  REQUIRE(plan.preview.status == gml::archipelago::ResyncPreview::Status::kAvailable);
  REQUIRE_EQ(plan.preview.to_grant.size(), 1);
  CHECK_EQ(plan.preview.to_grant[0].item, 8);  // the server's placement is authoritative
  REQUIRE_EQ(plan.binding.held.size(), 1);
  CHECK_EQ(plan.binding.held[0].reason, "wait");
  REQUIRE_EQ(plan.binding.held_found.size(), 1);
  CHECK_EQ(plan.binding.held_found[0].item.location, 501);
  CHECK_EQ(plan.binding.held_found[0].reason, "unsupported");

  t.Load(std::move(plan.binding));
  auto batch = t.Take(2);
  REQUIRE_EQ(batch.items.size(), 1);
  CHECK_EQ(batch.items[0].location, 501);
  REQUIRE(t.MarkFound(501));
  batch = t.Take(2);
  REQUIRE_EQ(batch.items.size(), 1);
  CHECK(batch.mode == ItemBatch::Mode::kRetry);
  CHECK_EQ(batch.items[0].item, 8);
  REQUIRE(t.MarkApplied(0));
  CHECK(t.Take(2).items.empty());
}

TEST_CASE("game_given_pickup_clears_an_unreceived_found_hold") {
  auto t = Connected(SaveAfter({1}, 1), {1});
  REQUIRE(t.Found(500, 9, 1, 0));
  REQUIRE_EQ(t.Take(1).items.size(), 1);
  REQUIRE(t.MarkFoundHeld(500, HoldKind::kTemporary, "-"));
  REQUIRE(t.GivenByGame(500, 9));

  t.RetryHeld();
  CHECK(t.Take(1).items.empty());
  CHECK(t.Binding().held_found.empty());
  std::vector<Item> receipt{Own(1, 9, 500)};
  t.OnReceived(1, receipt);
  CHECK(t.Take(1).items.empty());
  CHECK(t.Binding().Received(1));
  REQUIRE_EQ(t.TakeAbsorbed().size(), 1);
}

TEST_CASE("game_given_pickup_clears_a_matching_indexed_found_hold") {
  auto t = Connected(SaveAfter({1}, 1), {1});
  REQUIRE(t.Found(500, 9, 1, 0));
  REQUIRE_EQ(t.Take(1).items.size(), 1);
  REQUIRE(t.MarkFoundHeld(500, HoldKind::kTemporary, "unsafe"));

  std::vector<Item> receipt{Own(1, 9, 500)};
  t.OnReceived(1, receipt);
  CHECK(t.Take(1).items.empty());
  CHECK_FALSE(t.Binding().Received(1));
  REQUIRE(t.GivenByGame(500, 8));
  CHECK_EQ(t.Binding().pickups.size(), 1);
  CHECK_FALSE(t.Binding().Received(1));
  REQUIRE_EQ(t.TakeWarnings().size(), 1);
  int64_t game_item = 0;
  SUBCASE("matching item") { game_item = 9; }
  SUBCASE("unknown item") { game_item = 0; }
  REQUIRE(t.GivenByGame(500, game_item));
  CHECK(t.TakeWarnings().empty());
  t.RetryHeld();
  CHECK(t.Take(1).items.empty());
  CHECK(t.Binding().Received(1));
}

TEST_CASE("unverified_already_given_evidence_checks_the_item_of_an_indexed_hold") {
  auto online = Connected(SaveAfter({1}, 1), {1});
  REQUIRE(online.Found(500, 9, 1, 0));
  REQUIRE_EQ(online.Take(1).items.size(), 1);
  REQUIRE(online.MarkFoundHeld(500, HoldKind::kTemporary, "unsafe"));
  auto list = Packet(0, {1});
  list.push_back(Own(1, 9, 500));
  online.OnReceived(0, list);
  REQUIRE(online.Take(1).items.empty());
  REQUIRE_EQ(online.Binding().held.size(), 1);

  ItemTracker offline;
  offline.Load(online.Binding());
  int64_t item = 0;
  SUBCASE("unknown placement matches the receipt") { item = 0; }
  SUBCASE("a known different item still leaves the receipt due") { item = 8; }
  REQUIRE(offline.GivenByGame(500, item));

  auto saved = SaveBinding::Decode(offline.Binding().Encode());
  REQUIRE(saved);
  ItemTracker reopened;
  reopened.Load(*saved);
  reopened.OnConnected();
  reopened.OnReceived(0, list);
  auto batch = reopened.Take(1);
  if (item == 0) {
    CHECK(reopened.Binding().pickups.empty());
    CHECK(batch.items.empty());
    CHECK(reopened.Binding().Received(1));
    REQUIRE_EQ(reopened.TakeAbsorbed().size(), 1);
    CHECK(reopened.TakeWarnings().empty());
  } else {
    REQUIRE_EQ(batch.items.size(), 1);
    CHECK_EQ(batch.items[0].item, 9);
    CHECK_FALSE(reopened.Binding().Received(1));
    CHECK(reopened.TakeAbsorbed().empty());
    REQUIRE_EQ(reopened.TakeWarnings().size(), 1);
    REQUIRE_EQ(reopened.Binding().pickups.size(), 1);
    REQUIRE(reopened.MarkApplied(1));
    CHECK(reopened.Binding().pickups.empty());
    CHECK(reopened.Take(1).items.empty());
  }
}

TEST_CASE("resync_preserves_a_converted_found_hold_when_already_given_differs") {
  auto t = Connected(SaveAfter({1}, 1), {1});
  REQUIRE(t.Found(500, 9, 1, 0));
  REQUIRE_EQ(t.Take(1).items.size(), 1);
  REQUIRE(t.MarkFoundHeld(500, HoldKind::kUnsupported, "unsupported after pickup"));
  auto old = Packet(0, {1});
  old.push_back(Own(1, 9, 500));
  t.OnReceived(0, old);
  REQUIRE(t.Take(1).items.empty());
  REQUIRE_EQ(t.Binding().held.size(), 1);

  auto server = Packet(0, {1});
  server.push_back(Own(1, 8, 500));
  t.OnReceived(0, server);
  REQUIRE(t.RolledBack());
  int64_t game_item = 0;
  SUBCASE("different item") { game_item = 7; }
  SUBCASE("matching item") { game_item = 8; }
  SUBCASE("unknown item") { game_item = 0; }
  REQUIRE(t.GivenByGame(500, game_item));

  auto plan = gml::archipelago::PlanResync(t.Binding(), old, server);
  REQUIRE(plan.preview.status == gml::archipelago::ResyncPreview::Status::kAvailable);
  if (game_item == 7) {
    REQUIRE_EQ(plan.binding.pickups.size(), 1);
    CHECK_EQ(plan.binding.pickups[0].item, 7);
    REQUIRE_EQ(plan.preview.to_grant.size(), 1);
    CHECK_EQ(plan.preview.to_grant[0].item, 8);
    REQUIRE_EQ(plan.preview.warnings.size(), 1);
    REQUIRE_EQ(plan.binding.held.size(), 1);
    CHECK_EQ(plan.binding.held[0].kind, HoldKind::kUnsupported);
    CHECK_EQ(plan.binding.held[0].reason, "unsupported after pickup");
    t.Load(std::move(plan.binding));
    auto batch = t.Take(2);
    REQUIRE(batch.mode == ItemBatch::Mode::kRetry);
    REQUIRE_EQ(batch.items.size(), 1);
    CHECK_EQ(batch.items[0].item, 8);
    REQUIRE(t.MarkApplied(1));
  } else {
    CHECK(plan.binding.pickups.empty());
    CHECK(plan.preview.to_grant.empty());
    REQUIRE_EQ(plan.preview.matched.size(), 2);
    CHECK_EQ(plan.preview.matched[1].location, 500);
    CHECK(plan.preview.warnings.empty());
    CHECK(plan.binding.held.empty());
    t.Load(std::move(plan.binding));
  }
  CHECK(t.Take(2).items.empty());
}

TEST_CASE("live_mismatch_evidence_survives_polling_reload_and_resync") {
  auto t = Connected(SaveAfter({1}, 1), {1});
  REQUIRE(t.Found(500, 501, 1, 0));
  REQUIRE_EQ(t.Take(1).items.size(), 1);
  REQUIRE(t.MarkFoundHeld(500, HoldKind::kUnsupported, "held at pickup"));
  auto old_list = Packet(0, {1});
  old_list.push_back(Own(1, 777, 500));
  t.OnReceived(0, old_list);
  REQUIRE(t.Take(1).items.empty());
  REQUIRE_EQ(t.Binding().held.size(), 1);

  REQUIRE(t.GivenByGame(500, 501));
  REQUIRE_EQ(t.TakeWarnings().size(), 1);
  CHECK(t.Take(1).items.empty());
  CHECK(t.TakeWarnings().empty());
  t.RetryHeld();
  auto retry = t.Take(1);
  REQUIRE(retry.mode == ItemBatch::Mode::kRetry);
  REQUIRE_EQ(retry.items.size(), 1);
  CHECK_EQ(retry.items[0].item, 777);
  REQUIRE(t.MarkHeld(1, HoldKind::kUnsupported, "held at pickup"));
  CHECK(t.TakeWarnings().empty());

  auto saved = SaveBinding::Decode(t.Binding().Encode());
  REQUIRE(saved);
  REQUIRE_EQ(saved->pickups.size(), 1);
  CHECK_EQ(saved->pickups[0].item, 501);
  REQUIRE_EQ(saved->held.size(), 1);
  CHECK_EQ(saved->held[0].reason, "held at pickup");

  ItemTracker reopened;
  reopened.Load(*saved);
  reopened.UseCachedList(old_list);
  CHECK(reopened.Take(1).items.empty());
  auto live_list = Packet(0, {1});
  live_list.push_back(Own(1, 501, 500));
  reopened.OnConnected();
  reopened.OnReceived(0, live_list);
  REQUIRE(reopened.RolledBack());

  auto plan = gml::archipelago::PlanResync(reopened.Binding(), old_list, live_list);
  REQUIRE(plan.preview.status == gml::archipelago::ResyncPreview::Status::kAvailable);
  CHECK(plan.preview.to_grant.empty());
  REQUIRE_EQ(plan.preview.matched.size(), 2);
  CHECK_EQ(plan.preview.matched[1].item, 501);
  CHECK(plan.preview.warnings.empty());
  reopened.Load(std::move(plan.binding));
  CHECK(reopened.Take(1).items.empty());
  CHECK(reopened.Binding().Received(1));
}

TEST_CASE("cached_indexed_hold_retains_already_given_evidence_until_live_receipt") {
  auto online = Connected(SaveAfter({1}, 1), {1});
  REQUIRE(online.Found(500, 501, 1, 0));
  REQUIRE_EQ(online.Take(1).items.size(), 1);
  REQUIRE(online.MarkFoundHeld(500, HoldKind::kUnsupported, "original Found hold"));
  auto old_list = Packet(0, {1});
  old_list.push_back(Own(1, 777, 500));
  online.OnReceived(0, old_list);
  REQUIRE(online.Take(1).items.empty());
  REQUIRE_EQ(online.Binding().held.size(), 1);
  auto saved = SaveBinding::Decode(online.Binding().Encode());
  REQUIRE(saved);

  int64_t game_item = 501;
  int64_t live_item = 777;
  SUBCASE("live server has the item the game gave") { live_item = 501; }
  SUBCASE("live server has the other item from the cache") { live_item = 777; }
  SUBCASE("game reports the cached item") { game_item = 777; }
  SUBCASE("game reports an unknown item") { game_item = 0; }

  ItemTracker offline;
  offline.Load(*saved);
  offline.UseCachedList(old_list);
  CHECK(offline.GivenByGame(500, game_item));
  CHECK(offline.TakeWarnings().empty());
  CHECK_EQ(offline.Binding().held.size(), 1);
  CHECK_EQ(offline.Binding().pickups.size(), 1);
  saved = SaveBinding::Decode(offline.Binding().Encode());
  REQUIRE(saved);

  ItemTracker reopened;
  reopened.Load(*saved);
  reopened.UseCachedList(old_list);
  CHECK(reopened.Take(1).items.empty());
  auto live_list = Packet(0, {1});
  live_list.push_back(Own(1, live_item, 500));
  reopened.OnConnected();
  reopened.OnReceived(0, live_list);

  if (live_item != 777) {
    REQUIRE(reopened.RolledBack());
    auto plan = gml::archipelago::PlanResync(reopened.Binding(), old_list, live_list);
    REQUIRE(plan.preview.status == gml::archipelago::ResyncPreview::Status::kAvailable);
    CHECK(plan.preview.to_grant.empty());
    CHECK_EQ(plan.preview.matched.size(), 2);
    CHECK(plan.preview.warnings.empty());
    reopened.Load(std::move(plan.binding));
  } else if (game_item == 501) {
    auto batch = reopened.Take(2);
    REQUIRE(batch.mode == ItemBatch::Mode::kRetry);
    REQUIRE_EQ(batch.items.size(), 1);
    CHECK_EQ(batch.items[0].item, 777);
    REQUIRE_EQ(reopened.Binding().held.size(), 1);
    CHECK_EQ(reopened.Binding().held[0].kind, HoldKind::kUnsupported);
    CHECK_EQ(reopened.Binding().held[0].reason, "original Found hold");
    REQUIRE_EQ(reopened.TakeWarnings().size(), 1);
    REQUIRE(reopened.MarkApplied(1));
  }

  CHECK(reopened.Take(2).items.empty());
  CHECK(reopened.Binding().Received(1));
  CHECK(reopened.Binding().pickups.empty());
  CHECK(reopened.TakeWarnings().empty());
}

TEST_CASE("already_given_before_transfer_retains_the_differing_receipt_and_grant") {
  auto t = Connected(SaveAfter({1}, 1), {1});
  REQUIRE(t.Found(500, 501, 1, 0));
  REQUIRE_EQ(t.Take(1).items.size(), 1);
  REQUIRE(t.MarkFoundHeld(500, HoldKind::kUnsupported, "held before transfer"));

  bool gap = false;
  SUBCASE("receipt is next") { gap = false; }
  SUBCASE("receipt is behind another entry") { gap = true; }
  auto old_list = gap ? Packet(0, {1, 2}) : Packet(0, {1});
  auto index = static_cast<int64_t>(old_list.size());
  old_list.push_back(Own(index, 777, 500));
  t.OnReceived(0, old_list);
  REQUIRE(t.GivenByGame(500, 501));  // the client reports this before polling the new receipt
  REQUIRE_EQ(t.Binding().held_found.size(), 1);
  CHECK_EQ(t.Binding().held_found[0].reason, "held before transfer");
  REQUIRE_EQ(t.Binding().pickups.size(), 1);
  CHECK_EQ(t.Binding().pickups[0].item, 501);
  auto saved = SaveBinding::Decode(t.Binding().Encode());
  REQUIRE(saved);
  t.Load(*saved);

  auto batch = t.Take(2);
  if (gap) {
    REQUIRE_EQ(batch.items.size(), 1);
    CHECK_EQ(batch.items[0].index, 1);
    REQUIRE(t.MarkApplied(1));
    batch = t.Take(2);
  }
  REQUIRE(batch.mode == ItemBatch::Mode::kRetry);
  REQUIRE_EQ(batch.items.size(), 1);
  CHECK_EQ(batch.items[0].item, 777);
  REQUIRE_EQ(t.Binding().held.size(), 1);
  CHECK_EQ(t.Binding().held[0].kind, HoldKind::kUnsupported);
  CHECK_EQ(t.Binding().held[0].reason, "held before transfer");
  REQUIRE_EQ(t.TakeWarnings().size(), 1);
  REQUIRE(t.MarkHeld(index, HoldKind::kUnsupported, "held before transfer"));

  auto new_list = gap ? Packet(0, {1, 2}) : Packet(0, {1});
  new_list.push_back(Own(index, 501, 500));
  t.OnReceived(0, new_list);
  REQUIRE(t.RolledBack());
  auto plan = gml::archipelago::PlanResync(t.Binding(), old_list, new_list);
  REQUIRE(plan.preview.status == gml::archipelago::ResyncPreview::Status::kAvailable);
  CHECK(plan.preview.to_grant.empty());
  CHECK(plan.preview.warnings.empty());
  t.Load(std::move(plan.binding));
  CHECK(t.Take(2).items.empty());
  CHECK(t.Binding().Received(index));
}

TEST_CASE("different_native_grant_keeps_a_found_hold_without_a_live_receipt") {
  auto t = Connected(SaveAfter({1}, 1), {1});
  REQUIRE(t.Found(500, 777, 1, 0));
  REQUIRE_EQ(t.Take(1).items.size(), 1);
  REQUIRE(t.MarkFoundHeld(500, HoldKind::kUnsupported, "held before receipt"));

  SUBCASE("only the verified live prefix is known") { CHECK_EQ(t.Pending(), 0); }
  SUBCASE("no item list is available") { t.ResetSession(); }
  SUBCASE("the cached receipt agrees with the native grant") {
    auto cached = Packet(0, {1});
    cached.push_back(Own(1, 501, 500));
    t.UseCachedList(std::move(cached));
  }
  REQUIRE(t.GivenByGame(500, 501));
  CHECK_EQ(t.Binding().held_found.size(), 1);
  CHECK_EQ(t.Binding().pickups.size(), 1);
  CHECK(t.TakeWarnings().empty());

  auto saved = SaveBinding::Decode(t.Binding().Encode());
  REQUIRE(saved);
  t.Load(*saved);
  auto old_list = Packet(0, {1});
  old_list.push_back(Own(1, 777, 500));
  t.OnConnected();
  t.OnReceived(0, old_list);
  auto batch = t.Take(1);
  REQUIRE_EQ(batch.items.size(), 1);
  CHECK(batch.mode == ItemBatch::Mode::kRetry);
  CHECK_EQ(batch.items[0].item, 777);
  CHECK_EQ(t.Binding().pickups.size(), 1);
  REQUIRE_EQ(t.Binding().held.size(), 1);
  CHECK_EQ(t.Binding().held[0].kind, HoldKind::kUnsupported);
  CHECK_EQ(t.Binding().held[0].reason, "held before receipt");
  REQUIRE(t.MarkHeld(1, HoldKind::kUnsupported, "held before receipt"));

  auto live_list = Packet(0, {1});
  live_list.push_back(Own(1, 501, 500));
  t.OnReceived(0, live_list);
  REQUIRE(t.RolledBack());
  auto plan = gml::archipelago::PlanResync(t.Binding(), old_list, live_list);
  REQUIRE(plan.preview.status == gml::archipelago::ResyncPreview::Status::kAvailable);
  CHECK(plan.preview.to_grant.empty());
}

TEST_CASE("already_given_before_transfer_preserves_the_requested_found_retry") {
  auto t = Connected(SaveAfter({1}, 1), {1});
  REQUIRE(t.Found(500, 501, 1, 0));
  REQUIRE_EQ(t.Take(1).items.size(), 1);
  REQUIRE(t.MarkFoundHeld(500, HoldKind::kTemporary, "try again later"));
  t.RetryHeld();

  std::vector<Item> receipt{Own(1, 777, 500)};
  t.OnReceived(1, receipt);
  REQUIRE(t.GivenByGame(500, 501));
  auto batch = t.Take(2);
  REQUIRE_EQ(batch.items.size(), 1);
  CHECK(batch.mode == ItemBatch::Mode::kRetry);
  CHECK_EQ(batch.items[0].item, 777);
  REQUIRE_EQ(t.Binding().held.size(), 1);
  CHECK_EQ(t.Binding().held[0].reason, "try again later");
  REQUIRE(t.MarkApplied(1));
  CHECK(t.Take(2).items.empty());
}

TEST_CASE("second_matching_native_report_resolves_a_found_hold_on_either_side_of_transfer") {
  auto t = Connected(SaveAfter({1}, 1), {1});
  auto unrelated = Packet(1, {2});
  t.OnReceived(1, unrelated);
  REQUIRE_EQ(t.Take(1).items.size(), 1);
  REQUIRE(t.MarkHeld(1, HoldKind::kUnsupported, "unrelated hold"));

  REQUIRE(t.Found(500, 777, 1, 0));
  REQUIRE_EQ(t.Take(1).items.size(), 1);
  REQUIRE(t.MarkFoundHeld(500, HoldKind::kTemporary, "original Found hold"));
  REQUIRE(t.GivenByGame(500, 501));

  std::vector<Item> receipt{Own(2, 777, 500)};
  t.OnReceived(2, receipt);
  SUBCASE("before the first receipt poll") { CHECK_EQ(t.Binding().held_found.size(), 1); }
  SUBCASE("after the hold takes its index") {
    CHECK(t.Take(1).items.empty());
    CHECK_EQ(t.Binding().held.size(), 2);
  }
  REQUIRE(t.GivenByGame(500, 777));

  t.RetryHeld();
  auto batch = t.Take(3);
  REQUIRE(batch.mode == ItemBatch::Mode::kRetry);
  REQUIRE_EQ(batch.items.size(), 1);
  CHECK_EQ(batch.items[0].index, 1);
  CHECK(t.Binding().Received(2));
  REQUIRE_EQ(t.Binding().held.size(), 1);
  CHECK_EQ(t.Binding().held[0].reason, "unrelated hold");
  CHECK_EQ(t.Binding().held[0].kind, HoldKind::kUnsupported);
  REQUIRE(t.MarkApplied(1));
  CHECK(t.Take(3).items.empty());
}

TEST_CASE("a_second_wildcard_report_survives_missing_and_cached_lists") {
  for (bool const indexed : {false, true}) {
    for (bool const cached : {false, true}) {
      CAPTURE(indexed);
      CAPTURE(cached);
      auto t = Connected(SaveAfter({1}, 1), {1});
      auto items = Packet(0, {1, 2});
      t.OnReceived(0, items);
      REQUIRE_EQ(t.Take(1).items.size(), 1);
      REQUIRE(t.MarkHeld(1, HoldKind::kUnsupported, "unrelated hold"));

      REQUIRE(t.Found(500, 777, 1, 0));
      REQUIRE_EQ(t.Take(1).items.size(), 1);
      REQUIRE(t.MarkFoundHeld(500, HoldKind::kTemporary, "original Found hold"));
      items.push_back(Own(2, 777, 500));
      if (indexed) {
        t.OnReceived(0, items);
        REQUIRE(t.Take(1).items.empty());
        REQUIRE_EQ(t.Binding().held.size(), 2);
      }
      t.ResetSession();
      REQUIRE(t.GivenByGame(500, 501));

      auto saved = SaveBinding::Decode(t.Binding().Encode());
      REQUIRE(saved);
      ItemTracker reloaded;
      reloaded.Load(*saved);
      if (cached) reloaded.UseCachedList(items);
      REQUIRE(reloaded.GivenByGame(500, 0));
      REQUIRE_EQ(reloaded.Binding().pickups.size(), 1);
      CHECK_EQ(reloaded.Binding().pickups[0].item, 0);

      saved = SaveBinding::Decode(reloaded.Binding().Encode());
      REQUIRE(saved);
      reloaded.Load(*saved);
      reloaded.OnConnected();
      reloaded.OnReceived(0, items);
      auto batch = reloaded.Take(3);
      REQUIRE(batch.mode == ItemBatch::Mode::kRetry);
      REQUIRE_EQ(batch.items.size(), 1);
      CHECK_EQ(batch.items[0].index, 1);
      CHECK(reloaded.Binding().Received(2));
      REQUIRE_EQ(reloaded.Binding().held.size(), 1);
      CHECK_EQ(reloaded.Binding().held[0].reason, "unrelated hold");
      REQUIRE(reloaded.MarkApplied(1));
      CHECK(reloaded.Take(3).items.empty());
      CHECK(reloaded.TakeWarnings().empty());
    }
  }
}

TEST_CASE("resync_redelivery_of_an_omitted_indexed_hold_is_fresh") {
  auto t = Connected(SaveAfter({1}, 1), {1});
  REQUIRE(t.Found(500, 777, 1, 0));
  REQUIRE_EQ(t.Take(1).items.size(), 1);
  REQUIRE(t.MarkFoundHeld(500, HoldKind::kUnsupported, "held before transfer"));
  auto old_list = Packet(0, {1});
  old_list.push_back(Own(1, 777, 500));
  t.OnReceived(0, old_list);
  REQUIRE(t.Take(1).items.empty());
  REQUIRE_EQ(t.Binding().held.size(), 1);

  auto live_list = Packet(0, {1});
  t.OnReceived(0, live_list);
  REQUIRE(t.RolledBack());
  auto plan = gml::archipelago::PlanResync(t.Binding(), old_list, live_list);
  REQUIRE(plan.preview.status == gml::archipelago::ResyncPreview::Status::kAvailable);
  CHECK(plan.preview.to_grant.empty());
  CHECK(plan.binding.held.empty());
  CHECK(plan.binding.held_found.empty());
  t.Load(std::move(plan.binding));
  CHECK(t.Take(2).items.empty());

  std::vector<Item> redelivered{Own(1, 777, 500)};
  t.OnReceived(1, redelivered);
  auto batch = t.Take(2);
  REQUIRE(batch.mode == ItemBatch::Mode::kLive);
  REQUIRE_EQ(batch.items.size(), 1);
  CHECK_EQ(batch.items[0].item, 777);
  CHECK(t.Binding().held.empty());
  REQUIRE(t.MarkApplied(1));
  CHECK(t.Take(2).items.empty());
}

TEST_CASE("binding_v2_requires_one_physical_line_but_preserves_escaped_breaks") {
  constexpr std::string_view kPrefix =
      "archipelago-save 2 id x applied 0 fp 0000000000000000 slot 1 seed 1 held 0 pickups 0 "
      "held_found 1 500 9 0 t ";
  for (std::string_view const reason : {"one\ntwo", "one\rtwo", "one\r\ntwo"}) {
    CHECK_FALSE(SaveBinding::Decode(std::string(kPrefix) + std::string(reason) + " name P"));
  }
  auto line = std::string(kPrefix) + "one%0D%0Atwo name P";
  auto saved = SaveBinding::Decode(line);
  REQUIRE(saved);
  REQUIRE_EQ(saved->held_found.size(), 1);
  CHECK_EQ(saved->held_found[0].reason, "one\r\ntwo");
  CHECK_EQ(saved->Encode(), line);

  auto legacy = SaveBinding::Decode(
      "archipelago-save 1 id x applied 1 fp 0 slot 1 seed 1 "
      "held 1 0:t:one\ntwo pickups 0 name P");
  REQUIRE(legacy);
  REQUIRE_EQ(legacy->held.size(), 1);
  CHECK_EQ(legacy->held[0].reason, "one\ntwo");
}

TEST_CASE("binding_v1_keeps_legacy_dash_and_v2_retains_an_indexed_literal_dash") {
  auto old = SaveBinding::Decode(
      "archipelago-save 1 id x applied 1 fp 0 slot 1 seed 1 "
      "held 1 0:t:%2D pickups 0 name P");
  REQUIRE(old);
  REQUIRE_EQ(old->held.size(), 1);
  CHECK(old->held[0].reason.empty());
  CHECK(old->Encode().starts_with("archipelago-save 1 "));

  auto current = SaveBinding::Decode(
      "archipelago-save 2 id x applied 1 fp 0 slot 1 seed 1 "
      "held 1 0:t:%2D pickups 0 held_found 0 name P");
  REQUIRE(current);
  REQUIRE_EQ(current->held.size(), 1);
  CHECK_EQ(current->held[0].reason, "-");
  CHECK(current->Encode().starts_with("archipelago-save 2 "));
}

TEST_CASE("binding_v2_requires_an_indexed_hold_reason_token") {
  auto decode = [](std::string_view reason) {
    return SaveBinding::Decode("archipelago-save 2 id x applied 1 fp 0 slot 1 seed 1 held 1 0:t:" +
                               std::string(reason) + " pickups 0 held_found 0 name P");
  };
  CHECK_FALSE(decode(""));
  auto empty = decode("-");
  REQUIRE(empty);
  REQUIRE_EQ(empty->held.size(), 1);
  CHECK(empty->held[0].reason.empty());
  auto dash = decode("%2D");
  REQUIRE(dash);
  REQUIRE_EQ(dash->held.size(), 1);
  CHECK_EQ(dash->held[0].reason, "-");

  auto legacy = SaveBinding::Decode(
      "archipelago-save 1 id x applied 1 fp 0 slot 1 seed 1 held 1 0:t: pickups 0 name P");
  REQUIRE(legacy);
  REQUIRE_EQ(legacy->held.size(), 1);
  CHECK(legacy->held[0].reason.empty());
}

TEST_CASE("binding_v2_validates_held_found_and_returns_to_v1_without_it") {
  constexpr std::string_view kPrefix =
      "archipelago-save 2 id x applied 0 fp 0000000000000000 slot 1 seed 1 held 0 pickups 0";
  auto decode = [&](std::string_view fields) {
    return SaveBinding::Decode(std::string(kPrefix) + " held_found " + std::string(fields) +
                               " name P");
  };
  auto saved = decode("2 500 9 1 t %2D 501 9 2 u -");
  REQUIRE(saved);
  REQUIRE_EQ(saved->held_found.size(), 2);
  CHECK_EQ(saved->held_found[0].reason, "-");
  CHECK(saved->held_found[1].reason.empty());
  CHECK_EQ(saved->Encode(),
           std::string(kPrefix) + " held_found 2 500 9 1 t %2D 501 9 2 u - name P");
  CHECK_FALSE(decode("1 500 9 1 t"));
  CHECK_FALSE(decode("1 -500 9 1 t -"));
  CHECK_FALSE(decode("1 500 9 1 x -"));
  CHECK_FALSE(decode("1 500 9 1 t %AX"));
  CHECK_FALSE(decode("2 500 9 1 t - 500 9 2 u -"));
  CHECK_FALSE(SaveBinding::Decode(std::string(kPrefix) + " name P"));
  CHECK_FALSE(SaveBinding::Decode("archipelago-save 3 id x"));

  saved->held_found.clear();
  CHECK_EQ(saved->Encode(),
           "archipelago-save 1 id x applied 0 fp 0000000000000000 slot 1 seed 1 held 0 pickups 0 "
           "name P");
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
