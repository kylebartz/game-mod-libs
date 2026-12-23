#include <cstddef>
#include <cstdint>
#include <utility>
#include <vector>

#include <doctest/doctest.h>
#include <gml/archipelago/items.hpp>

using gml::archipelago::HoldKind;
using gml::archipelago::Item;
using gml::archipelago::ItemBatch;
using gml::archipelago::ItemLedger;
using gml::archipelago::ItemTracker;
using gml::archipelago::SaveBinding;

namespace {

// Items as a ReceivedItems packet starting at `index` carries them.
std::vector<Item> packet(int64_t index, const std::vector<int64_t>& ids) {
  std::vector<Item> out;
  out.reserve(ids.size());
  for (auto id : ids)
    out.push_back({.index = index++, .item = id, .location = 100 + id, .player = 1, .flags = 0});
  return out;
}

std::vector<int64_t> ids(int64_t n, int64_t modulo = 7) {
  std::vector<int64_t> out;
  out.reserve(static_cast<size_t>(n));
  for (int64_t i = 0; i < n; ++i) out.push_back(i % modulo);
  return out;
}

// A tracker whose save is `binding`, connected to a server holding `list`.
ItemTracker connected(SaveBinding binding, const std::vector<int64_t>& list) {
  ItemTracker t;
  t.load(std::move(binding));
  t.on_connected();
  if (!list.empty()) t.on_received(0, packet(0, list));
  return t;
}

// What a save that applied the first n entries of `list` looks like.
SaveBinding save_after(const std::vector<int64_t>& list, int64_t n) {
  SaveBinding b = SaveBinding::create();
  b.seed = "1";
  b.slot = 1;
  b.slot_name = "P";

  auto items = packet(0, list);
  for (int64_t i = 0; i < n; ++i)
    b.fingerprint =
        gml::archipelago::fingerprint_step(b.fingerprint, items[static_cast<size_t>(i)]);
  b.applied_count = n;
  return b;
}

}  // namespace

TEST_CASE("ledger_index_zero_replaces_the_list") {
  ItemLedger l;
  l.on_connected();
  l.on_received(0, packet(0, {1, 2, 3}));
  CHECK(l.items().size() == 3);

  l.on_received(0, packet(0, {7, 8}));
  REQUIRE(l.items().size() == 2);
  CHECK(l.items()[0].item == 7);
}

TEST_CASE("ledger_appends_and_skips_overlap") {
  ItemLedger l;
  l.on_connected();
  l.on_received(0, packet(0, {1, 2}));

  CHECK(l.on_received(2, packet(2, {3})) == ItemLedger::Result::Applied);
  CHECK(l.on_received(1, packet(1, {2, 3, 4})) == ItemLedger::Result::Applied);
  CHECK((l.items().size() == 4 && l.items()[3].item == 4 && l.items()[3].index == 3));
}

TEST_CASE("ledger_gap_needs_sync") {
  ItemLedger l;
  CHECK(l.on_received(3, packet(3, {1})) == ItemLedger::Result::NeedSync);  // list not known

  l.on_connected();
  l.on_received(0, packet(0, {1}));
  CHECK(l.on_received(5, packet(5, {9})) == ItemLedger::Result::NeedSync);
  CHECK(l.items().size() == 1);
}

TEST_CASE("tracker_never_dedupes_identical_items") {
  auto t = connected(save_after({}, 0), {42, 42, 42, 42, 42});
  CHECK(t.pending() == 5);
  CHECK(t.take(100).items.size() == 5);
}

TEST_CASE("tracker_replays_from_applied_count") {
  std::vector<int64_t> const list{1, 2, 3, 4};
  ItemTracker none;
  none.load(save_after(list, 0));
  CHECK(none.take(10).items.empty());  // nothing until the list is known

  auto fresh = connected(save_after(list, 0), list);
  CHECK(fresh.take(10).items.size() == 4);  // a new save gets everything

  auto later = connected(save_after(list, 3), list);
  auto b = later.take(10);
  CHECK((b.items.size() == 1 && b.items[0].index == 3 && b.mode == ItemBatch::Mode::CatchUp));

  auto older = connected(save_after(list, 1), list);
  CHECK(older.take(10).items.size() == 3);  // an older save gets more again
}

TEST_CASE("tracker_detects_shorter_and_different_lists") {
  std::vector<int64_t> const list{1, 2, 3, 4};
  auto shorter = connected(save_after(list, 4), {1, 2});
  CHECK(shorter.verify() == ItemTracker::Verdict::Shorter);
  CHECK(shorter.take(10).items.empty());
  CHECK(shorter.pending() == 0);

  // same length, other entries: a regenerated or re-hosted room
  auto different = connected(save_after(list, 3), {1, 2, 9, 4, 5});
  CHECK(different.verify() == ItemTracker::Verdict::Different);
  CHECK(different.take(10).items.empty());
  CHECK(!different.mark_applied(3));

  // the same prefix with more appended is fine
  auto longer = connected(save_after(list, 3), {1, 2, 3, 4, 5, 6});
  CHECK((longer.verify() == ItemTracker::Verdict::Ok && longer.pending() == 3));
}

TEST_CASE("tracker_batches_stop_where_catch_up_ends") {
  auto t = connected(save_after({}, 0), {1, 2, 3});
  t.on_received(3, packet(3, {4, 5}));  // live

  CHECK(t.mark_applied(0));
  auto b = t.take(100);
  CHECK((b.mode == ItemBatch::Mode::CatchUp && b.items.size() == 2 && b.remaining == 2));

  CHECK((t.mark_applied(1) && t.mark_applied(2)));
  b = t.take(100);
  CHECK((b.mode == ItemBatch::Mode::Live && b.items.size() == 2 && b.remaining == 0));

  t.load(t.binding());  // a save was loaded: all of it is backlog now
  CHECK(t.take(100).mode == ItemBatch::Mode::CatchUp);
}

TEST_CASE("tracker_applies_in_order_only") {
  auto t = connected(save_after({}, 0), {1, 2, 3});
  CHECK(!t.mark_applied(1));  // not the next one
  CHECK((t.mark_applied(0) && t.mark_applied(1)));
  CHECK(!t.mark_applied(1));  // already applied
  CHECK((t.binding().applied_count == 2 && t.binding().received(1) && !t.binding().received(2)));
}

TEST_CASE("tracker_held_item_doesnt_block_later_ones") {
  const int64_t total = 12'000;
  const size_t budget = 256;
  auto t = connected(save_after({}, 0), ids(total));

  // the very first item can't be applied (say, its inventory slot is full)
  auto first = t.take(budget);
  CHECK(first.items.front().index == 0);
  CHECK(t.mark_held(0, HoldKind::Temporary, "inventory full"));
  for (size_t i = 1; i < first.items.size(); ++i) t.mark_applied(first.items[i].index);

  int ticks = 1;
  std::vector<int64_t> order;
  while ((t.pending() != 0U) && ticks < 1000) {
    auto batch = t.take(budget);
    CHECK(batch.mode == ItemBatch::Mode::CatchUp);
    for (const auto& item : batch.items) {
      order.push_back(item.index);
      t.mark_applied(item.index);
    }
    ++ticks;
  }

  CHECK(t.binding().applied_count == total);
  CHECK(order.size() == static_cast<size_t>(total) - first.items.size());
  bool in_order = true;
  for (size_t i = 0; i < order.size(); ++i) {
    in_order = in_order && std::cmp_equal(order[i], first.items.size() + i);
  }
  CHECK(in_order);
  CHECK((t.binding().held.size() == 1 && t.binding().held[0].reason == "inventory full"));
  CHECK((!t.binding().received(0) && t.binding().received(1) && t.binding().received(total - 1)));

  // a safe point: retry it, and this time it works
  t.retry_held();
  auto retry = t.take(budget);
  CHECK((retry.mode == ItemBatch::Mode::Retry && retry.items.size() == 1 &&
         retry.items[0].index == 0));
  CHECK(t.mark_applied(0));
  CHECK((t.binding().held.empty() && t.binding().received(0) && t.pending() == 0));
}

TEST_CASE("tracker_retries_held_items_next_session") {
  auto t = connected(save_after({}, 0), {1, 2, 3});
  CHECK(t.mark_held(0, HoldKind::Unsupported, "unknown item"));
  CHECK((t.mark_applied(1) && t.mark_applied(2)));
  CHECK(t.take(10).items.empty());  // held, not due: nothing to offer

  // still held when retried and failing again: its reason is updated, not duplicated
  t.retry_held();
  CHECK(t.mark_held(0, HoldKind::Temporary, "still no room"));
  CHECK((t.binding().held.size() == 1 && t.binding().held[0].kind == HoldKind::Temporary));

  // the save is written and loaded by an updated mod: the held entry is offered first
  auto saved = SaveBinding::decode(t.binding().encode());
  REQUIRE(saved);
  REQUIRE(saved->held.size() == 1);
  CHECK(saved->held[0].reason == "still no room");

  ItemTracker next = connected(*saved, {1, 2, 3, 4});
  auto b = next.take(10);
  CHECK((b.mode == ItemBatch::Mode::Retry && b.items.size() == 1 && b.items[0].item == 1));
  CHECK(next.mark_applied(0));
  b = next.take(10);
  CHECK((b.mode == ItemBatch::Mode::CatchUp && b.items.size() == 1 && b.items[0].index == 3));
}

TEST_CASE("tracker_crash_mid_batch_replays_from_the_save") {
  std::vector<int64_t> const list = ids(1000);
  auto saved = save_after(list, 500);
  auto t = connected(saved, list);
  for (int64_t i = 500; i < 700; ++i) t.mark_applied(i);

  // crash: nothing was saved, the save still says 500
  auto again = connected(saved, list);
  CHECK(again.take(64).items.front().index == 500);
}

TEST_CASE("binding_round_trips") {
  SaveBinding b = SaveBinding::create();
  CHECK((b.save_id.size() == 16 && !b.bound()));
  b.seed = "38274619283746";
  b.slot = 2;
  b.slot_name = "Player One";
  b.applied_count = 1234;
  b.fingerprint = 0xfedcba9876543210ULL;
  b.held = {{.index = 3, .kind = HoldKind::Temporary, .reason = "no room: 100%"},
            {.index = 77, .kind = HoldKind::Unsupported, .reason = ""}};

  auto back = SaveBinding::decode(b.encode());
  REQUIRE(back);
  CHECK((back->save_id == b.save_id && back->seed == b.seed && back->slot == 2 &&
         back->slot_name == "Player One" && back->applied_count == 1234 &&
         back->fingerprint == b.fingerprint && back->held.size() == 2 &&
         back->held[0].reason == "no room: 100%" && back->held[1].kind == HoldKind::Unsupported));
  CHECK((back->received(2) && !back->received(3) && !back->received(1234)));

  SaveBinding odd = SaveBinding::create();
  odd.seed = "seed with spaces";  // escaped
  odd.slot = 1;
  auto o = SaveBinding::decode(odd.encode());
  CHECK((o && o->seed == "seed with spaces"));

  auto fresh = SaveBinding::decode(SaveBinding::create().encode());
  CHECK((fresh && !fresh->bound() && fresh->applied_count == 0 && !fresh->save_id.empty()));

  CHECK(!SaveBinding::decode("nonsense"));
  CHECK(
      !SaveBinding::decode("archipelago-save 1 id x applied 1 fp 0 slot 1 seed 1 held 1 5:t:- "
                           "pickups 0 name P"));  // held
                                                  // >=
                                                  // N
  CHECK(!SaveBinding::decode(
      "archipelago-save 1 id x applied 1 fp 0 slot 1 seed 1 held 0 name P"));  // no pickups list

  SaveBinding p = SaveBinding::create();
  p.seed = "1";
  p.slot = 1;
  p.pickups = {{.player = 1, .location = 500, .item = 9}, {.player = 4, .location = -7, .item = 3}};

  auto pb = SaveBinding::decode(p.encode());
  REQUIRE(pb);
  CHECK((pb->pickups.size() == 2 && pb->pickups[1].player == 4 && pb->pickups[1].location == -7 &&
         pb->pickups[1].item == 3));
  CHECK((pb->picked_up(1, 500) && !pb->picked_up(2, 500) && !pb->picked_up(1, 9)));
}

// ---------------------------------------------------------------- own-world grants at pickup

namespace {

// The server's entry for an own-world item found at `location` by slot 1 (the save's slot).
Item own(int64_t index, int64_t item, int64_t location) {
  return {.index = index, .item = item, .location = location, .player = 1, .flags = 0};
}

}  // namespace

TEST_CASE("pickup_is_granted_once_and_the_server_entry_is_absorbed") {
  auto t = connected(save_after({1, 2}, 2), {1, 2});
  CHECK(t.found(500, 9, 1, 1));
  CHECK(!t.found(500, 9, 1, 1));  // already offered
  CHECK(t.pending() == 1);

  auto b = t.take(10);
  CHECK((b.mode == ItemBatch::Mode::Found && b.items.size() == 1 && b.items[0].index == -1 &&
         b.items[0].item == 9 && b.items[0].location == 500 && b.items[0].flags == 1));

  CHECK((t.mark_found(500) && !t.mark_found(500)));
  CHECK(t.binding().pickups.size() == 1);
  CHECK(!t.found(500, 9, 1, 0));  // in the save's list: never granted twice

  std::vector<Item> entry{own(2, 9, 500)};
  t.on_received(2, entry);

  CHECK(t.take(10).items.empty());  // applied silently: no new item
  CHECK((t.binding().applied_count == 3 && t.binding().received(2) && t.binding().pickups.empty()));
  auto absorbed = t.take_absorbed();
  CHECK((absorbed.size() == 1 && absorbed[0].index == 2 && absorbed[0].location == 500));
  CHECK((t.take_absorbed().empty() && t.take_warnings().empty()));
  CHECK(t.pending() == 0);
  CHECK(!t.found(500, 9, 1, 0));  // the save has the server's entry now
}

TEST_CASE("pickup_only_for_this_exact_slot_and_a_bound_save_with_a_list") {
  auto t = connected(save_after({1}, 1), {1});
  CHECK(!t.found(600, 9, 2, 0));   // another player's item
  CHECK(!t.found(601, 9, 77, 0));  // an item-link group's
  CHECK(t.found(602, 9, 1, 0));

  ItemTracker unbound;
  unbound.load(SaveBinding::create());
  unbound.on_connected();
  CHECK((!unbound.found(600, 9, -1, 0) && !unbound.found(600, 9, 1, 0)));

  ItemTracker no_list;  // never connected, no cached list: wait for the server
  no_list.load(save_after({1}, 1));
  CHECK(!no_list.found(600, 9, 1, 0));

  ItemTracker other_list;  // a list that isn't this save's (rolled back): wait
  other_list.load(save_after({1, 2}, 2));
  other_list.use_cached_list(packet(0, {7}));
  CHECK(!other_list.found(600, 9, 1, 0));
}

TEST_CASE("pickup_not_granted_when_the_save_has_the_server_entry") {
  std::vector<Item> list = packet(0, {1});
  list.push_back(own(1, 9, 500));

  ItemTracker t;
  auto b = save_after({1}, 1);
  b.fingerprint = gml::archipelago::fingerprint_step(b.fingerprint, list[1]);
  b.applied_count = 2;
  t.load(b);
  t.use_cached_list(list);

  CHECK(!t.found(500, 9, 1, 0));
  CHECK(t.found(501, 9, 1, 0));
}

TEST_CASE("pickup_offline_with_the_cached_list") {
  ItemTracker t;
  t.load(save_after({1, 2, 3}, 2));
  t.use_cached_list(packet(0, {1, 2, 3}));

  CHECK(t.found(500, 9, 1, 0));
  auto b = t.take(10);
  CHECK((b.mode == ItemBatch::Mode::Found && b.items.size() == 1));  // the cached entry 2 waits
  CHECK(t.mark_found(500));

  CHECK((t.take(10).items.empty() && t.pending() == 0));
  CHECK(!t.mark_applied(2));  // a cached list isn't live
  CHECK(t.binding().applied_count == 2);

  // connecting later: the server's list has entry 2 and the pickup's entry
  t.on_connected();
  std::vector<Item> list = packet(0, {1, 2, 3});
  list.push_back(own(3, 9, 500));
  t.on_received(0, list);

  b = t.take(10);
  CHECK((b.mode == ItemBatch::Mode::CatchUp && b.items.size() == 1 && b.items[0].index == 2));
  CHECK(t.mark_applied(2));
  CHECK((t.take(10).items.empty() && t.binding().applied_count == 4));
  CHECK(t.take_absorbed().size() == 1);
}

TEST_CASE("pickup_found_but_not_granted_gives_way_to_the_server_entry") {
  auto t = connected(save_after({1}, 1), {1});
  CHECK(t.found(500, 9, 1, 0));

  std::vector<Item> entry{own(1, 9, 500)};
  t.on_received(1, entry);  // the server was quicker than the game

  auto b = t.take(10);
  CHECK((b.mode == ItemBatch::Mode::Live && b.items.size() == 1 && b.items[0].index == 1));
  CHECK(!t.mark_found(500));
  CHECK((t.mark_applied(1) && t.binding().pickups.empty() && t.pending() == 0));
}

TEST_CASE("pickup_with_another_item_on_the_server_grants_both_and_warns") {
  auto t = connected(save_after({1}, 1), {1});
  CHECK(t.found(500, 9, 1, 0));
  t.take(10);
  CHECK(t.mark_found(500));

  std::vector<Item> entry{own(1, 8, 500)};
  t.on_received(1, entry);

  auto b = t.take(10);
  CHECK((b.items.size() == 1 && b.items[0].item == 8));  // never dropped
  CHECK((t.take_warnings().size() == 1 && t.take_absorbed().empty()));
  CHECK(t.binding().pickups.empty());
  CHECK(t.mark_applied(1));
}

TEST_CASE("pickup_entry_inside_a_batch_is_absorbed_in_order") {
  auto saved = save_after({1, 2}, 1);
  saved.pickups = {{.player = 1, .location = 500, .item = 9}};
  std::vector<Item> list = packet(0, {1, 2});
  list.push_back(own(2, 9, 500));
  auto more = packet(3, {3});
  list.insert(list.end(), more.begin(), more.end());

  ItemTracker t;
  t.load(saved);
  t.on_connected();
  t.on_received(0, list);

  auto b = t.take(100);
  CHECK((b.items.size() == 1 && b.items[0].index == 1));  // stops before the pickup's entry
  CHECK(t.mark_applied(1));

  b = t.take(100);
  CHECK((b.items.size() == 1 && b.items[0].index == 3));
  CHECK((t.binding().applied_count == 3 && t.binding().pickups.empty()));
  CHECK(t.mark_applied(3));
}

TEST_CASE("pickup_rollback_to_an_older_save_gets_the_item_again") {
  // The older save has neither the grant nor the pickup record: the server's entry is a new item.
  std::vector<Item> list = packet(0, {1});
  list.push_back(own(1, 9, 500));

  ItemTracker t;
  t.load(save_after({1}, 1));
  t.on_connected();
  t.on_received(0, list);

  auto b = t.take(10);
  CHECK((b.items.size() == 1 && b.items[0].item == 9));
  CHECK(t.take_absorbed().empty());
}

TEST_CASE("pickup_whose_log_line_was_deleted_stays_recorded") {
  // The server never sends the entry: the record stays and still prevents a second grant.
  auto t = connected(save_after({1}, 1), {1});
  CHECK(t.found(500, 9, 1, 0));
  t.take(10);
  CHECK(t.mark_found(500));

  auto saved = SaveBinding::decode(t.binding().encode());
  REQUIRE(saved);
  auto again = connected(*saved, {1});
  CHECK(!again.found(500, 9, 1, 0));
  CHECK((again.take(10).items.empty() && again.binding().pickups.size() == 1));
}

// ---------------------------------------------------------------- server rollback and re-sync

using gml::archipelago::plan_resync;
using gml::archipelago::ResyncPreview;

namespace {

Item entry(int64_t index, int64_t item, int64_t location, int player) {
  return {.index = index, .item = item, .location = location, .player = player, .flags = 0};
}

// A save that applied all of `items`.
SaveBinding applied_all(const std::vector<Item>& items) {
  SaveBinding b = SaveBinding::create();
  b.seed = "1";
  b.slot = 1;
  b.applied_count = static_cast<int64_t>(items.size());
  b.fingerprint = gml::archipelago::fingerprint(items);
  return b;
}

}  // namespace

TEST_CASE("rolled_back_list_stops_every_item") {
  auto t = connected(save_after({1, 2, 3}, 3), {1, 9});
  CHECK(t.rolled_back());
  CHECK((t.take(10).items.empty() && t.pending() == 0));
  CHECK(!t.found(500, 9, 1, 0));
  CHECK(!t.mark_applied(2));
}

TEST_CASE("resync_matches_by_identity_with_duplicates") {
  // Two copies of item 7 from different locations, and two identical starting items.
  std::vector<Item> old{entry(0, 5, -2, 0), entry(1, 5, -2, 0), entry(2, 7, 100, 2),
                        entry(3, 7, 101, 3), entry(4, 9, 200, 1)};
  auto save = applied_all(old);
  // Restored from an older backup, then the checks were sent again, in another order, and one
  // new item came.
  std::vector<Item> server{entry(0, 5, -2, 0),  entry(1, 5, -2, 0),  entry(2, 7, 101, 3),
                           entry(3, 9, 200, 1), entry(4, 7, 100, 2), entry(5, 8, 300, 2)};

  auto plan = plan_resync(save, old, server);
  auto& p = plan.preview;
  CHECK(p.status == ResyncPreview::Status::Available);
  CHECK((p.matched.size() == 3 && p.to_grant.size() == 1 && p.to_grant[0].index == 5));
  CHECK((p.kept.empty() && p.unmatched.empty() && p.warnings.empty()));
  CHECK((plan.binding.applied_count == 6 &&
         plan.binding.fingerprint == gml::archipelago::fingerprint(server)));
  CHECK((plan.binding.held.size() == 1 && plan.binding.held[0].index == 5));

  // committed: the save matches the server again, and only the new item is offered
  ItemTracker t;
  t.load(save);
  t.on_connected();
  t.on_received(0, server);
  CHECK(t.rolled_back());

  t.load(plan.binding);
  CHECK(!t.rolled_back());

  auto b = t.take(10);
  CHECK((b.mode == ItemBatch::Mode::Retry && b.items.size() == 1 && b.items[0].item == 8));
  CHECK((t.mark_applied(5) && t.pending() == 0 && t.binding().held.empty()));
}

TEST_CASE("resync_reports_starting_inventory_differences_without_guessing") {
  std::vector<Item> old{entry(0, 5, -2, 0), entry(1, 5, -2, 0), entry(2, 7, 100, 2)};
  auto save = applied_all(old);
  // One starting item fewer, an admin /send of item 6, and the real item.
  std::vector<Item> server{entry(0, 5, -2, 0), entry(1, 6, -1, 0), entry(2, 7, 100, 2)};

  auto plan = plan_resync(save, old, server);
  auto& p = plan.preview;
  CHECK(p.status == ResyncPreview::Status::Available);
  CHECK((p.matched.size() == 1 && p.to_grant.empty()));  // item 6 is not granted: reported only
  CHECK(p.unmatched.size() == 2);
  CHECK((p.unmatched[0].item == 5 && p.unmatched[0].save == 2 && p.unmatched[0].server == 1));
  CHECK((p.unmatched[1].item == 6 && p.unmatched[1].save == 0 && p.unmatched[1].server == 1));
  CHECK(plan.binding.applied_count == 3);
}

TEST_CASE("resync_keeps_items_the_server_doesnt_have_yet") {
  std::vector<Item> old{entry(0, 7, 100, 2), entry(1, 9, 200, 1)};
  auto save = applied_all(old);
  std::vector<Item> server{entry(0, 7, 100, 2)};  // 9@200 not re-sent yet

  auto plan = plan_resync(save, old, server);
  CHECK((plan.preview.kept.size() == 1 && plan.preview.kept[0].location == 200));
  CHECK((plan.binding.pickups.size() == 1 && plan.binding.pickups[0].player == 1 &&
         plan.binding.pickups[0].item == 9));

  ItemTracker t;
  t.load(save);
  t.on_connected();
  t.on_received(0, server);
  t.load(plan.binding);

  std::vector<Item> resent{entry(1, 9, 200, 1)};
  t.on_received(1, resent);         // the check is sent again: the server's entry comes
  CHECK(t.take(10).items.empty());  // applied silently, not given twice
  CHECK((t.take_absorbed().size() == 1 && t.binding().applied_count == 2 &&
         t.binding().pickups.empty()));
}

TEST_CASE("resync_gives_held_items_again_with_their_reasons") {
  std::vector<Item> old{entry(0, 5, -2, 0), entry(1, 7, 100, 2), entry(2, 8, 101, 2)};
  auto save = applied_all(old);
  save.held = {{.index = 0, .kind = HoldKind::Temporary, .reason = "no room"},
               {.index = 1, .kind = HoldKind::Unsupported, .reason = "unknown item"}};
  std::vector<Item> server{entry(0, 8, 101, 2), entry(1, 7, 100, 2), entry(2, 5, -2, 0),
                           entry(3, 6, 102, 2)};

  auto plan = plan_resync(save, old, server);
  auto& p = plan.preview;
  CHECK((p.matched.size() == 1 && p.matched[0].item == 8));
  CHECK((p.to_grant.size() == 3 && p.unmatched.empty()));

  const auto& held = plan.binding.held;
  CHECK(held.size() == 3);
  CHECK((held[0].index == 1 && held[0].kind == HoldKind::Unsupported &&
         held[0].reason == "unknown item"));
  CHECK((held[1].index == 2 && held[1].reason == "no room"));
  CHECK((held[2].index == 3 && held[2].kind == HoldKind::Temporary));
}

TEST_CASE("resync_with_another_item_at_a_location_grants_and_warns") {
  std::vector<Item> old{entry(0, 7, 100, 2)};
  auto save = applied_all(old);
  std::vector<Item> server{entry(0, 4, 100, 2)};
  auto plan = plan_resync(save, old, server);
  CHECK((plan.preview.to_grant.size() == 1 && plan.preview.warnings.size() == 1));
}

TEST_CASE("resync_needs_the_old_list") {
  std::vector<Item> old{entry(0, 7, 100, 2), entry(1, 9, 200, 1)};
  auto save = applied_all(old);
  std::vector<Item> server{entry(0, 9, 200, 1)};

  CHECK(plan_resync(save, {}, server).preview.status == ResyncPreview::Status::Unavailable);
  std::vector<Item> other{entry(0, 7, 100, 2), entry(1, 9, 201, 1)};  // damaged or another list
  CHECK(plan_resync(save, other, server).preview.status == ResyncPreview::Status::Unavailable);
  std::vector<Item> part{entry(0, 7, 100, 2)};  // cut short
  CHECK(plan_resync(save, part, server).preview.status == ResyncPreview::Status::Unavailable);
  CHECK(plan_resync(save, old, old).preview.status == ResyncPreview::Status::NotNeeded);
}

TEST_CASE("pending_doesnt_count_a_find_twice") {
  auto t = connected(save_after({1}, 1), {1});
  CHECK((t.found(500, 9, 1, 0) && t.pending() == 1));
  std::vector<Item> entry{own(1, 9, 500)};
  t.on_received(1, entry);
  CHECK(t.pending() == 1);
}

// ---------------------------------------------------------------- the game gave the item itself

TEST_CASE("game_given_item_is_recorded_and_never_offered") {
  auto t = connected(save_after({1, 2}, 2), {1, 2});
  CHECK(t.given_by_game(500, 9));
  CHECK((t.take(10).items.empty() && t.pending() == 0));  // nothing to give
  CHECK((t.binding().pickups.size() == 1 && t.binding().pickups[0].item == 9));
  CHECK(!t.found(500, 9, 1, 0));  // a later grant attempt (at load) is left out too

  std::vector<Item> entry{own(2, 9, 500)};
  t.on_received(2, entry);
  CHECK(t.take(10).items.empty());  // the server's entry is applied silently
  CHECK((t.binding().applied_count == 3 && t.binding().pickups.empty()));
  CHECK((t.take_absorbed().size() == 1 && t.take_warnings().empty()));
}

TEST_CASE("game_given_item_replaces_a_find_not_granted_yet") {
  auto t = connected(save_after({1}, 1), {1});
  CHECK(t.found(500, 9, 1, 0));
  CHECK(t.given_by_game(500, 9));
  CHECK((t.take(10).items.empty() && t.pending() == 0));
}

TEST_CASE("game_given_item_unknown_matches_whatever_the_server_has") {
  auto t = connected(save_after({1}, 1), {1});
  CHECK(t.given_by_game(500, 0));  // not scouted: the item isn't known

  std::vector<Item> entry{own(1, 42, 500)};
  t.on_received(1, entry);
  CHECK((t.take(10).items.empty() && t.binding().applied_count == 2));
  CHECK(t.take_warnings().empty());
}

TEST_CASE("game_given_item_while_unbound_is_kept_for_the_slot") {
  ItemTracker t;
  t.load(SaveBinding::create());
  CHECK(t.given_by_game(500, 0));
  CHECK((t.binding().pickups.size() == 1 && t.binding().pickups[0].player == -1));

  auto back = SaveBinding::decode(t.binding().encode());
  CHECK((back && back->pickups.size() == 1 && back->pickups[0].player == -1));
}

TEST_CASE("game_given_item_the_save_already_has_is_not_recorded") {
  auto list = packet(0, {1});
  list.push_back(own(1, 9, 500));

  ItemTracker t;
  SaveBinding b = SaveBinding::create();
  b.seed = "1";
  b.slot = 1;
  for (const auto& i : list) b.fingerprint = gml::archipelago::fingerprint_step(b.fingerprint, i);
  b.applied_count = 2;
  t.load(b);
  t.on_connected();
  t.on_received(0, list);

  CHECK((!t.given_by_game(500, 9) && t.binding().pickups.empty()));
}
