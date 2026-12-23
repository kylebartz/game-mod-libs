// The client against a scripted fake server (fake_server.hpp): the rules SPEC.md states for a
// server that misbehaves on purpose: rollbacks, a re-sync that waits for the server, dropped
// connections at awkward moments, a large backlog, malformed packets, and binding.
//
// Each test has its own server (127.0.0.1, an ephemeral port) and its own folder for check logs
// and caches. `Game` stands in for a game: it polls the client every frame, answers bind
// proposals, applies items with a budget, and counts every grant so duplicates show.
#include "fake_server.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <functional>
#include <ios>
#include <map>
#include <random>
#include <ranges>
#include <ratio>
#include <sstream>
#include <string>
#include <system_error>
#include <thread>
#include <utility>
#include <variant>
#include <vector>

#include <doctest/doctest.h>
#include <gml/archipelago/client.hpp>
#include <gml/archipelago/session.hpp>

#include "gml/archipelago/check_log.hpp"
#include "gml/archipelago/item_list_cache.hpp"
#include "gml/archipelago/items.hpp"

#ifdef _WIN32

#include <windows.h>
// after windows.h
#include <psapi.h>
#else
#include <sys/resource.h>
#endif

namespace {

namespace ap = gml::archipelago;
namespace fs = std::filesystem;
using namespace std::chrono_literals;
using fake::json;

constexpr int kSelf = 1, kOther = 2;

struct TempDir {
  fs::path path;
  TempDir(const TempDir&) = delete;
  TempDir& operator=(const TempDir&) = delete;
  TempDir() {
    std::random_device rd;
    path = fs::temp_directory_path() /
           ("gml-archipelago-fake-" + std::to_string(rd()) + std::to_string(rd()));
    fs::create_directories(path);
  }
  ~TempDir() {
    std::error_code ec;
    fs::remove_all(path, ec);
  }
};

// An item another player found in their world for us.
ap::Item from_other(int64_t location, int64_t item) {
  return {.index = 0, .item = item, .location = location, .player = kOther, .flags = 0};
}

// A room whose slot has locations 1001.. (odd ones hold another player's item, even ones our
// own) and `items` items found by the other player.
fake::Room room_with(size_t items, size_t locations = 10) {
  fake::Room r;
  for (size_t k = 0; k < locations; ++k) {
    auto id = static_cast<int64_t>(1001 + k);
    r.locations[id] = {.item = static_cast<int64_t>(500 + k),
                       .receiver = ((id % 2) != 0) ? kOther : kSelf,
                       .flags = 0};
  }

  for (size_t k = 0; k < items; ++k) {
    r.items.push_back(from_other(static_cast<int64_t>(2001 + k), static_cast<int64_t>(100 + k)));
    r.items.back().index = static_cast<int64_t>(k);
  }
  return r;
}

template <typename E>
size_t count_of(const std::vector<ap::Event>& events) {
  return static_cast<size_t>(std::count_if(events.begin(), events.end(), [](const ap::Event& e) {
    return std::holds_alternative<E>(e);
  }));
}

struct Game {
  enum class Bind { Confirm, Decline, Ignore };

  explicit Game(const fs::path& dir) : client(config(dir)) {}
  explicit Game(const ap::Config& c) : client(c) {}
  static ap::Config config(const fs::path& dir) {
    ap::Config c;
    c.game = "Test Game";
    c.mod_version = "test-1";
    c.check_log_dir = dir;
    return c;
  }

  ap::Client client;
  std::vector<ap::Event> events;
  Bind bind = Bind::Confirm;
  bool apply = true;
  size_t budget = 64;
  std::map<int64_t, int> applied;                  // server entry index -> times applied
  std::map<std::pair<int, int64_t>, int> granted;  // (finder, location) -> times given
  std::vector<ap::ItemBatch::Mode> modes;          // of every batch
  size_t refused_reports = 0;                      // mark_* calls the client rejected

  void frame() {
    for (auto& e : client.poll()) {
      if (std::holds_alternative<ap::event::BindProposed>(e)) {
        if (bind == Bind::Confirm) client.confirm_bind();
        if (bind == Bind::Decline) client.decline_bind();
      }
      events.push_back(std::move(e));
    }

    if (!apply) return;
    auto batch = client.pending_items(budget);
    if (!batch.items.empty()) modes.push_back(batch.mode);
    for (const auto& item : batch.items) {
      bool ok = false;
      if (batch.mode == ap::ItemBatch::Mode::Found) {
        ok = client.mark_found(item.location);
      } else {
        ok = client.mark_applied(item.index);
        if (ok) ++applied[item.index];
      }
      if (!ok) ++refused_reports;
      if (ok && item.location > 0) ++granted[{item.player, item.location}];
    }
  }
  bool run_until(const std::function<bool()>& pred, std::chrono::milliseconds timeout = 15s) {
    auto end = std::chrono::steady_clock::now() + timeout;
    for (;;) {
      frame();
      if (pred()) return true;
      if (std::chrono::steady_clock::now() >= end) return false;
      // NOLINTNEXTLINE(bugprone-unsafe-functions) -- a game's frame: nothing to block on
      std::this_thread::sleep_for(2ms);
    }
  }
  void run_for(std::chrono::milliseconds d) {
    run_until([] { return false; }, d);
  }
  template <typename E>
  [[nodiscard]] size_t count() const {
    return count_of<E>(events);
  }
  template <typename E>
  [[nodiscard]] const E* last() const {
    for (const auto& event : std::ranges::reverse_view(events)) {
      if (auto* e = std::get_if<E>(&event)) return e;
    }
    return nullptr;
  }
  [[nodiscard]] bool connected() const { return client.state() == ap::ConnectionState::Connected; }
  // Every server entry applied once, every real location's item given once.
  [[nodiscard]] bool no_duplicates() const {
    for (const auto& [index, n] : applied) {
      if (n != 1) {
        std::printf("  entry %lld applied %d times\n", static_cast<long long>(index), n);
        return false;
      }
    }

    for (const auto& [key, n] : granted) {
      if (n != 1) {
        std::printf("  location %lld of player %d given %d times\n",
                    static_cast<long long>(key.second), key.first, n);
        return false;
      }
    }
    return refused_reports == 0;
  }
  [[nodiscard]] bool logged(const std::string& text) const {
    for (const auto& e : events) {
      if (const auto* l = std::get_if<ap::event::Log>(&e);
          (l != nullptr) && l->text.find(text) != std::string::npos)
        return true;
    }
    return false;
  }
};

// A save bound to the fake room's slot, made by a first session that applied the whole list.
ap::SaveBinding bound_save(fake::Server& server, const fs::path& dir) {
  Game g(dir);
  g.client.load_save(ap::SaveBinding::create());
  g.client.connect(server.url(), "Player");

  auto n = server.with_room([](fake::Room& r) { return static_cast<int64_t>(r.items.size()); });
  bool const ok = g.run_until([&] {
    return g.client.binding().bound() && g.client.binding().applied_count == n &&
           g.client.pending_count() == 0;
  });

  CHECK(ok);
  CHECK(g.no_duplicates());
  return g.client.binding();
}

bool has_location(const json& command, int64_t id) {
  auto locations = command.value("locations", std::vector<int64_t>{});
  return std::ranges::find(locations, id) != locations.end();
}

size_t checks_sent(const fake::Server& s, int64_t id) {
  size_t n = 0;
  for (const auto& c : s.commands("LocationChecks")) n += has_location(c, id) ? 1U : 0U;
  return n;
}

// ---------------------------------------------------------------- binding

TEST_CASE("fake_bind_confirm_merges_unbound_checks") {
  TempDir const dir;
  fake::Server server(room_with(3));
  Game g(dir.path);
  auto save = ap::SaveBinding::create();
  g.client.load_save(save);

  CHECK(g.client.check(1001) == ap::CheckResult::SavedUnbound);  // played offline first

  g.bind = Game::Bind::Ignore;
  g.client.connect(server.url(), "Player");
  CHECK(g.run_until([&] { return g.count<ap::event::BindProposed>() == 1; }));
  if (const auto* p = g.last<ap::event::BindProposed>()) {
    CHECK(p->slot == kSelf);
    CHECK(p->slot_name == "Player");
    CHECK(p->unbound_checks == 1);
  }

  // Nothing of the unbound save goes out, and no items come in, before the player confirms.
  g.run_for(300ms);
  CHECK(checks_sent(server, 1001) == 0);
  CHECK(g.applied.empty());
  CHECK(!g.client.binding().bound());

  g.client.confirm_bind();
  CHECK(g.run_until([&] { return g.applied.size() == 3; }));
  CHECK(g.count<ap::event::SaveBound>() == 1);
  if (const auto* b = g.last<ap::event::SaveBound>()) CHECK(b->merged_checks == 1);
  CHECK(fake::wait_until([&] { return checks_sent(server, 1001) >= 1; }));
  CHECK(g.run_until([&] { return g.count<ap::event::CheckConfirmed>() == 1; }));

  auto b = g.client.binding();
  CHECK(b.bound());
  CHECK(b.seed == server.with_room([](fake::Room& r) { return r.seed; }));
  CHECK(b.slot == kSelf);
  CHECK(b.applied_count == 3);
  CHECK(std::ranges::all_of(g.modes, [](auto m) { return m == ap::ItemBatch::Mode::CatchUp; }));
  CHECK(!fs::exists(dir.path / ap::CheckLog::unbound_file_name(save.save_id)));
  CHECK(fs::exists(dir.path / ap::CheckLog::merged_file_name(save.save_id, b.seed, b.slot)));
  CHECK(g.no_duplicates());
}

TEST_CASE("fake_bind_declined_stays_unbound_until_next_connect") {
  TempDir const dir;
  fake::Server server(room_with(3));
  Game g(dir.path);
  g.bind = Game::Bind::Decline;
  g.client.load_save(ap::SaveBinding::create());
  g.client.check(1001);
  g.client.connect(server.url(), "Player");

  CHECK(g.run_until([&] { return g.count<ap::event::BindProposed>() == 1; }));
  g.run_for(300ms);
  CHECK(!g.client.binding().bound());
  CHECK((g.client.pending_count() == 0 && g.applied.empty()));
  CHECK(checks_sent(server, 1001) == 0);

  // A reconnect after a drop doesn't ask again in the same connect()...
  server.drop();
  CHECK(g.run_until([&] { return server.count("Connect") == 2 && g.connected(); }));
  g.run_for(300ms);
  CHECK(g.count<ap::event::BindProposed>() == 1);

  // ... a new connect() does.
  g.bind = Game::Bind::Confirm;
  g.client.connect(server.url(), "Player");
  CHECK(g.run_until([&] { return g.count<ap::event::SaveBound>() == 1 && g.applied.size() == 3; }));
  CHECK(g.count<ap::event::BindProposed>() == 2);
  CHECK(fake::wait_until([&] { return checks_sent(server, 1001) >= 1; }));
  CHECK(g.no_duplicates());
}

TEST_CASE("fake_bound_save_of_another_seed_is_refused") {
  TempDir const dir;
  fake::Server server(room_with(3));
  auto save = ap::SaveBinding::create();
  save.seed = "99998888777766665555";
  save.slot = kSelf;
  save.slot_name = "Player";

  Game g(dir.path);
  g.client.load_save(save);
  g.client.connect(server.url(), "Player");
  CHECK(g.run_until([&] { return g.count<ap::event::BindingProblem>() == 1; }));
  if (const auto* p = g.last<ap::event::BindingProblem>()) {
    CHECK(p->kind == ap::event::BindingProblem::Kind::SeedMismatch);
    CHECK(p->save_seed == save.seed);
    CHECK(p->server_seed == server.with_room([](fake::Room& r) { return r.seed; }));
  }

  CHECK(g.client.check(1001) == ap::CheckResult::SavedOffline);
  g.run_for(500ms);
  CHECK(server.count("Connect") == 0);  // not even Connect
  CHECK(server.count("LocationChecks") == 0);
  CHECK((g.applied.empty() && g.client.pending_count() == 0));
  CHECK(g.count<ap::event::BindingProblem>() == 1);  // once
  CHECK(g.client.binding().seed == save.seed);
}

TEST_CASE("fake_bound_save_of_another_slot_is_refused") {
  TempDir const dir;
  fake::Server server(room_with(3));
  auto seed = server.with_room([](fake::Room& r) { return r.seed; });
  auto save = ap::SaveBinding::create();
  save.seed = seed;
  save.slot = 7;  // the server says "Player" is slot 1
  save.slot_name = "Player";

  Game g(dir.path);
  g.client.load_save(save);
  g.client.connect(server.url(), "Somebody");  // a bound save connects as its own slot
  CHECK(g.run_until([&] { return g.count<ap::event::BindingProblem>() == 1; }));
  if (const auto* p = g.last<ap::event::BindingProblem>()) {
    CHECK(p->kind == ap::event::BindingProblem::Kind::SlotMismatch);
    CHECK((p->save_slot == 7 && p->server_slot == kSelf));
  }
  CHECK((!server.commands("Connect").empty() &&
         server.commands("Connect").front().value("name", "") == "Player"));

  g.client.check(1001);
  g.run_for(500ms);
  CHECK(server.count("LocationChecks") == 0);
  CHECK((g.applied.empty() && g.client.pending_count() == 0));
  CHECK(g.client.binding().slot == 7);
}

TEST_CASE("fake_refused_slot") {
  TempDir const dir;
  fake::Server const server(room_with(0));
  Game g(dir.path);
  g.client.load_save(ap::SaveBinding::create());
  g.client.connect(server.url(), "Nobody");

  CHECK(g.run_until([&] { return g.count<ap::event::Refused>() == 1; }));
  if (const auto* r = g.last<ap::event::Refused>()) {
    CHECK(r->errors == std::vector<std::string>{"InvalidSlot"});
  }
  CHECK(g.client.state() == ap::ConnectionState::Refused);
  CHECK(!g.client.binding().bound());
}

// ---------------------------------------------------------------- server rollback

TEST_CASE("fake_rollback_stops_items_and_clears_when_restored") {
  TempDir const dir;
  fake::Server server(room_with(5));
  auto save = bound_save(server, dir.path);
  auto newer = server.with_room([](fake::Room& r) { return r.items; });
  server.with_room([](fake::Room& r) { r.items.resize(3); });  // restored from an older backup

  Game g(dir.path);
  g.client.load_save(save);
  g.client.connect(server.url(), "Player");

  CHECK(g.run_until([&] { return g.count<ap::event::ServerRollback>() == 1; }));
  if (const auto* r = g.last<ap::event::ServerRollback>()) {
    CHECK((r->save_items == 5 && r->server_items == 3));
    CHECK(r->resync_available);
  }
  CHECK(g.client.server_rollback());

  // No items while it lasts, new ones neither; checks are still logged and sent.
  server.give({from_other(2100, 900)});
  CHECK(g.client.check(1001) == ap::CheckResult::Sending);
  CHECK(fake::wait_until([&] { return checks_sent(server, 1001) >= 1; }));
  g.run_for(300ms);
  CHECK((g.applied.empty() && g.client.pending_count() == 0));
  CHECK(g.client.received_items().empty());
  CHECK(g.count<ap::event::ServerRollback>() == 1);  // once

  // The host restores the latest backup and the game reconnects: items flow again.
  server.with_room([&](fake::Room& r) {
    r.items = newer;
    r.items.push_back(from_other(2101, 901));
    r.items.back().index = 5;
    r.checked.clear();
  });
  server.drop();

  CHECK(g.run_until([&] { return g.count<ap::event::ServerRollbackResolved>() == 1; }));
  if (const auto* r = g.last<ap::event::ServerRollbackResolved>()) CHECK(!r->by_resync);
  CHECK(g.run_until([&] { return g.applied.size() == 1 && g.applied.contains(5); }));
  CHECK(!g.client.server_rollback());
  CHECK(g.client.binding().applied_count == 6);
  CHECK(fake::wait_until([&] { return checks_sent(server, 1001) >= 2; }));  // resent
  CHECK(g.no_duplicates());
}

TEST_CASE("fake_rollback_same_length_other_entries") {
  TempDir const dir;
  fake::Server server(room_with(5));
  auto save = bound_save(server, dir.path);
  server.with_room([](fake::Room& r) { r.items[2].item = 4242; });  // re-hosted: another list

  Game g(dir.path);
  g.client.load_save(save);
  g.client.connect(server.url(), "Player");

  CHECK(g.run_until([&] { return g.count<ap::event::ServerRollback>() == 1; }));
  if (const auto* r = g.last<ap::event::ServerRollback>()) {
    CHECK((r->save_items == 5 && r->server_items == 5));
  }
  g.run_for(200ms);
  CHECK(g.applied.empty());
}

TEST_CASE("fake_rollback_detected_mid_session") {
  TempDir const dir;
  fake::Server server(room_with(5));
  auto save = bound_save(server, dir.path);

  Game g(dir.path);
  g.client.load_save(save);
  g.client.connect(server.url(), "Player");
  CHECK(g.run_until([&] { return g.connected(); }));
  g.run_for(200ms);
  CHECK(g.count<ap::event::ServerRollback>() == 0);

  // The full list again (as a Sync answer), now shorter.
  server.with_room([](fake::Room& r) { r.items.resize(2); });
  server.send(
      json::array({server.with_room([&](fake::Room&) { return server.received_items(0); })}));

  CHECK(g.run_until([&] { return g.count<ap::event::ServerRollback>() == 1; }));
  CHECK(g.client.server_rollback());
}

// A save that applied [S, A, B, C, D] (S a starting item); the server re-hosted without its save
// now has [S, C, A, E, S]: other order, B and D missing, E new, S twice.
struct ResyncSetup {
  TempDir dir;
  fake::Server server{room_with(0)};
  ap::SaveBinding save;
  std::vector<ap::Item> old_list, new_list;

  ResyncSetup() {
    ap::Item const s{.index = 0, .item = 77, .location = -2, .player = 0, .flags = 0};
    auto a = from_other(2001, 101);
    auto b = from_other(2002, 102);
    auto c = from_other(2003, 103);
    auto d = from_other(2004, 104);
    auto e = from_other(2005, 105);

    old_list = {s, a, b, c, d};
    new_list = {s, c, a, e, s};
    for (size_t k = 0; k < old_list.size(); ++k) old_list[k].index = static_cast<int64_t>(k);
    for (size_t k = 0; k < new_list.size(); ++k) new_list[k].index = static_cast<int64_t>(k);

    server.with_room([&](fake::Room& r) { r.items = old_list; });
    save = bound_save(server, dir.path);
    server.with_room([&](fake::Room& r) { r.items = new_list; });
  }
};

TEST_CASE("fake_resync_matches_by_identity") {
  ResyncSetup s;
  Game g(s.dir.path);
  g.client.load_save(s.save);
  g.client.connect(s.server.url(), "Player");

  CHECK(g.run_until([&] { return g.count<ap::event::ResyncReady>() == 1; }));
  CHECK(g.count<ap::event::ServerRollback>() == 1);
  if (const auto* r = g.last<ap::event::ServerRollback>()) CHECK(r->resync_available);
  if (const auto* r = g.last<ap::event::ResyncReady>()) CHECK(r->available);

  auto p = g.client.preview_resync();
  CHECK(p.status == ap::ResyncPreview::Status::Available);
  CHECK(p.matched.size() == 2);  // C and A, by (finding player, location), not by position
  CHECK((p.to_grant.size() == 1 && !p.to_grant.empty() && p.to_grant[0].location == 2005));
  CHECK(p.kept.size() == 2);  // B and D
  CHECK(p.unmatched.size() == 1);
  if (!p.unmatched.empty()) {
    CHECK((p.unmatched[0].item == 77 && p.unmatched[0].save == 1 && p.unmatched[0].server == 2));
  }
  CHECK(g.applied.empty());  // the preview changes nothing

  auto done = g.client.resync();
  CHECK(done.status == ap::ResyncPreview::Status::Available);
  CHECK(g.run_until([&] { return g.count<ap::event::ServerRollbackResolved>() == 1; }));
  if (const auto* r = g.last<ap::event::ServerRollbackResolved>()) CHECK(r->by_resync);
  CHECK(g.run_until([&] { return g.applied.size() == 1 && g.applied.contains(3); }));  // E
  CHECK((!g.modes.empty() && g.modes.back() == ap::ItemBatch::Mode::Retry));

  auto b = g.client.binding();
  CHECK(b.applied_count == 5);
  CHECK(b.pickups.size() == 2);  // B and D kept, applied silently when they come back

  // The other player's B comes back: applied silently, not given again.
  s.server.give({from_other(2002, 102)});
  CHECK(g.run_until([&] { return g.count<ap::event::PickupsConfirmed>() == 1; }));
  if (const auto* c = g.last<ap::event::PickupsConfirmed>()) {
    CHECK((c->items.size() == 1 && !c->items.empty() && c->items[0].location == 2002));
  }

  g.run_for(200ms);
  CHECK(g.client.binding().applied_count == 6);
  CHECK(g.client.binding().pickups.size() == 1);
  CHECK(g.applied.size() == 1);
  CHECK(g.no_duplicates());
}

TEST_CASE("fake_resync_unavailable_without_the_item_list_cache") {
  ResyncSetup const s;
  for (const auto& e : fs::directory_iterator(s.dir.path)) {
    if (e.path().filename().string().starts_with("items-")) fs::remove(e.path());
  }

  Game g(s.dir.path);
  g.client.load_save(s.save);
  g.client.connect(s.server.url(), "Player");

  CHECK(g.run_until([&] { return g.count<ap::event::ResyncReady>() == 1; }));
  if (const auto* r = g.last<ap::event::ServerRollback>()) CHECK(!r->resync_available);
  if (const auto* r = g.last<ap::event::ResyncReady>()) CHECK(!r->available);
  CHECK(g.client.preview_resync().status == ap::ResyncPreview::Status::Unavailable);
  CHECK(g.client.resync().status == ap::ResyncPreview::Status::Unavailable);

  g.run_for(200ms);
  CHECK(g.client.server_rollback());
  CHECK(g.client.binding().applied_count == 5);
  CHECK(g.applied.empty());
}

TEST_CASE("fake_resync_unavailable_with_a_damaged_item_list_cache") {
  ResyncSetup const s;
  // Line 4 of 7 (entry 2) damaged: only entries 0 and 1 are readable, fewer than N = 5.
  auto path = s.dir.path / ap::ItemListCache::file_name(s.save.seed, s.save.slot);
  std::vector<std::string> lines;
  {
    std::ifstream in(path);
    for (std::string line; std::getline(in, line);) lines.push_back(line);
  }

  CHECK(lines.size() == 7);
  if (lines.size() > 4) lines[4] = "2 garbage";
  {
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    for (const auto& l : lines) out << l << "\n";
  }

  Game g(s.dir.path);
  g.client.load_save(s.save);
  g.client.connect(s.server.url(), "Player");
  CHECK(g.run_until([&] { return g.count<ap::event::ResyncReady>() == 1; }));
  CHECK(g.client.preview_resync().status == ap::ResyncPreview::Status::Unavailable);
  CHECK(g.logged("kept under an old name"));
}

TEST_CASE("fake_resync_waits_for_the_readiness_probe") {
  ResyncSetup s;
  struct Held {
    int conn;
    json command;
  };
  std::vector<Held> probes;
  s.server.set_hook([&](fake::Conn& c, const json& command) {
    if (command.value("cmd", "") != "Get" || !command.contains("gml_archipelago_probe")) {
      return false;
    }
    probes.push_back({.conn = c.id, .command = command});
    return true;  // not answered yet: the server is "still processing"
  });
  auto probe_count = [&] { return s.server.with_room([&](fake::Room&) { return probes.size(); }); };

  Game g(s.dir.path);
  g.client.load_save(s.save);
  g.client.connect(s.server.url(), "Player");
  CHECK(
      g.run_until([&] { return g.count<ap::event::ServerRollback>() == 1 && probe_count() == 1; }));

  // Sync, then the probe, after the resent check log, on the same connection.
  {
    auto all = s.server.commands();
    int checks = -1;
    int sync = -1;
    int get = -1;
    for (int k = 0; std::cmp_less(k, all.size()); ++k) {
      auto cmd = all[static_cast<size_t>(k)].value("cmd", "");
      if (cmd == "LocationChecks" && checks < 0) checks = k;
      if (cmd == "Sync" && sync < 0) sync = k;
      if (cmd == "Get" && all[static_cast<size_t>(k)].contains("gml_archipelago_probe")) get = k;
    }
    CHECK((sync >= 0 && get > sync));
    CHECK((checks < 0 || checks < sync));  // no logged checks here, so none may be sent at all
  }

  g.run_for(300ms);
  CHECK(g.count<ap::event::ResyncReady>() == 0);
  CHECK(g.client.preview_resync().status == ap::ResyncPreview::Status::NotReady);
  CHECK(g.client.resync().status == ap::ResyncPreview::Status::NotReady);
  CHECK((g.client.binding().applied_count == 5 && g.client.server_rollback()));

  // The connection drops with the probe unanswered; the new connection probes again.
  s.server.drop();
  CHECK(g.run_until([&] { return probe_count() == 2; }));

  // The first connection's probe, answered late on the new one: stale, ignored.
  auto answer = [&](size_t k) {
    s.server.with_room([&](fake::Room&) {
      json reply = probes[k].command;
      reply.erase("conn");
      reply["cmd"] = "Retrieved";
      reply["keys"] = {{"gml_archipelago_probe", nullptr}};
      s.server.send(json::array({reply}));
    });
  };

  answer(0);
  g.run_for(300ms);
  CHECK(g.count<ap::event::ResyncReady>() == 0);
  CHECK(g.client.preview_resync().status == ap::ResyncPreview::Status::NotReady);

  answer(1);
  CHECK(g.run_until([&] { return g.count<ap::event::ResyncReady>() == 1; }));
  if (const auto* r = g.last<ap::event::ResyncReady>()) CHECK(r->available);
  CHECK(g.client.preview_resync().status == ap::ResyncPreview::Status::Available);
}

// ---------------------------------------------------------------- dropped connections

TEST_CASE("fake_drop_while_live_items_arrive") {
  TempDir const dir;
  fake::Server server(room_with(3));
  auto save = bound_save(server, dir.path);

  Game g(dir.path);
  g.budget = 1;  // slow, so drops land in the middle of applying
  g.client.load_save(save);
  g.client.connect(server.url(), "Player");
  CHECK(g.run_until([&] { return g.connected(); }));

  int64_t next = 0;
  for (int round = 0; round < 4; ++round) {
    for (int k = 0; k < 10; ++k, ++next) server.give({from_other(3000 + next, 700 + next)});
    server.drop();  // right behind the last packet
    CHECK(g.run_until([&] { return g.connected() && g.applied.size() >= 2; }));
  }

  CHECK(g.run_until([&] { return g.client.binding().applied_count == 43; }, 20s));
  g.run_for(200ms);
  CHECK(g.applied.size() == 40);
  CHECK(g.client.pending_count() == 0);
  CHECK(g.no_duplicates());
  CHECK(g.count<ap::event::ServerRollback>() == 0);
}

TEST_CASE("fake_drop_between_location_checks_and_the_reply") {
  TempDir const dir;
  fake::Server server(room_with(0));
  auto save = bound_save(server, dir.path);

  // The server processes the first LocationChecks for 1002 (our own item) and for 1001
  // (another player's), then the connection drops before it answers.
  std::atomic<bool> dropped{false};
  server.set_hook([&](fake::Conn& c, const json& command) {
    if (dropped || command.value("cmd", "") != "LocationChecks" || !has_location(command, 1002)) {
      return false;
    }
    dropped = true;
    fake::Conn muted;  // answers go nowhere
    server.answer(muted, command);
    c.close();
    return true;
  });

  Game g(dir.path);
  g.client.load_save(save);
  g.client.connect(server.url(), "Player");
  // The scout answer is in once lookup() knows the location.
  CHECK(g.run_until([&] { return g.client.lookup(1002).has_value(); }));

  g.client.check(1001);
  g.client.check(1002);  // own world: offered at once as Found
  g.client.goal();

  CHECK(g.run_until([&] { return dropped && g.connected() && server.connections() == 3; }));
  CHECK(g.run_until([&] { return g.count<ap::event::PickupsConfirmed>() == 1; }));
  CHECK(g.run_until([&] { return g.count<ap::event::CheckConfirmed>() == 2; }));

  g.run_for(500ms);
  CHECK((g.granted[{kSelf, 1002}] == 1));  // given once, at pickup
  CHECK(g.applied.empty());                // the server's entry for it was absorbed
  CHECK((g.client.binding().applied_count == 1 && g.client.binding().pickups.empty()));
  CHECK(g.count<ap::event::CheckConfirmed>() == 2);  // once per location
  CHECK(checks_sent(server, 1002) >= 2);             // resent on the new connection

  int goals = 0;  // resent on the new connection
  for (const auto& c : server.commands("StatusUpdate")) {
    goals += static_cast<int>(c.value("status", 0) == 30 && c.value("conn", 0) == 3);
  }
  CHECK(goals >= 1);
  CHECK(g.client.pending_check_count() == 0);
  CHECK(g.no_duplicates());
}

TEST_CASE("fake_drop_before_the_server_processes_checks") {
  TempDir const dir;
  fake::Server server(room_with(0));
  auto save = bound_save(server, dir.path);

  std::atomic<bool> dropped{false};
  server.set_hook([&](fake::Conn& c, const json& command) {
    if (dropped || command.value("cmd", "") != "LocationChecks" || !has_location(command, 1003)) {
      return false;
    }
    dropped = true;
    c.close();  // never processed
    return true;
  });

  Game g(dir.path);
  g.client.load_save(save);
  g.client.connect(server.url(), "Player");
  CHECK(g.run_until([&] { return g.client.lookup(1003).has_value(); }));

  g.client.check(1003);

  CHECK(g.run_until([&] { return g.count<ap::event::CheckConfirmed>() == 1; }));
  CHECK(server.with_room([](fake::Room& r) { return r.checked.count(1003) == 1; }));
  CHECK(server.connections() == 3);
  g.run_for(200ms);
  CHECK(g.no_duplicates());
}

// A Found item the game hasn't reported when the server's entry comes gives way to it.
TEST_CASE("fake_found_item_gives_way_to_the_server_entry") {
  TempDir const dir;
  fake::Server server(room_with(0));
  auto save = bound_save(server, dir.path);

  Game g(dir.path);
  g.client.load_save(save);
  g.client.connect(server.url(), "Player");
  CHECK(g.run_until([&] { return g.client.lookup(1004).has_value(); }));

  g.apply = false;  // the game is busy (a cutscene)
  g.client.check(1004);
  CHECK(fake::wait_until(
      [&] { return server.with_room([](fake::Room& r) { return r.items.size(); }) == 1; }));
  g.run_for(300ms);

  g.apply = true;
  CHECK(g.run_until([&] { return g.client.binding().applied_count == 1; }));
  g.run_for(200ms);
  CHECK((g.granted[{kSelf, 1004}] == 1));
  CHECK(g.applied.size() == 1);  // as the server's entry, not as a find
  CHECK(g.no_duplicates());
}

TEST_CASE("fake_drop_during_connect") {
  TempDir const dir;
  fake::Server server(room_with(3));
  std::atomic<int> drops{0};
  server.set_hook([&](fake::Conn& c, const json& command) {
    if (command.value("cmd", "") != "Connect" || drops >= 2) return false;
    ++drops;
    c.close();  // no answer to Connect
    return true;
  });

  Game g(dir.path);
  g.client.load_save(ap::SaveBinding::create());
  g.client.check(1001);
  g.client.connect(server.url(), "Player");

  CHECK(g.run_until([&] { return g.applied.size() == 3; }, 20s));
  g.run_for(100ms);
  CHECK(server.connections() == 3);
  CHECK(g.count<ap::event::BindProposed>() == 1);
  CHECK(g.count<ap::event::SaveBound>() == 1);
  CHECK(fake::wait_until([&] { return checks_sent(server, 1001) >= 1; }));
  CHECK(g.no_duplicates());
}

TEST_CASE("fake_drop_while_a_bind_is_proposed") {
  TempDir const dir;
  fake::Server server(room_with(3));
  Game g(dir.path);
  g.bind = Game::Bind::Ignore;
  auto save = ap::SaveBinding::create();
  g.client.load_save(save);
  g.client.check(1001);
  g.client.connect(server.url(), "Player");

  CHECK(g.run_until([&] { return g.count<ap::event::BindProposed>() == 1; }));

  server.stop();  // the player answers after the connection is gone
  CHECK(g.run_until([&] { return !g.connected(); }));
  g.client.confirm_bind();  // too late: nothing happens
  g.run_for(200ms);
  CHECK(g.count<ap::event::SaveBound>() == 0);
  CHECK(!g.client.binding().bound());

  server.start();
  CHECK(g.run_until([&] { return g.count<ap::event::BindProposed>() == 2; }, 20s));  // asked again
  g.client.confirm_bind();
  CHECK(g.run_until([&] { return g.applied.size() == 3; }));
  CHECK(g.count<ap::event::SaveBound>() == 1);
  if (const auto* b = g.last<ap::event::SaveBound>()) CHECK(b->merged_checks == 1);

  auto b = g.client.binding();
  auto merged = dir.path / ap::CheckLog::merged_file_name(save.save_id, b.seed, b.slot);
  CHECK((fs::exists(merged) && !fs::exists(merged.string() + ".2")));
  CHECK(fake::wait_until([&] { return checks_sent(server, 1001) >= 1; }));
  CHECK(g.no_duplicates());
}

// The session's sends race the socket closing under them: a send queued while the connection
// is going away must not take the I/O thread down.
TEST_CASE("fake_sends_while_the_connection_drops") {
  fake::Room const room = room_with(0, 400);
  fake::Server server(room);
  ap::SessionConfig cfg;
  cfg.game = "Test Game";
  ap::Session session(cfg);
  session.connect(server.url(), "Player");

  for (int round = 0; round < 4; ++round) {
    CHECK(fake::wait_until([&] { return session.state() == ap::ConnectionState::Connected; }));
    auto said = server.count("Say");
    std::atomic<bool> stop{false};
    std::thread spam([&] {
      for (int64_t k = 0; !stop; ++k) {
        // NOLINTNEXTLINE(bugprone-unsafe-functions) -- the pacing under test: bursts
        if (k % 64 == 0) std::this_thread::sleep_for(100us);
        session.location_checks({1001 + (k % 400)});
        session.say("hello");
        session.get({"key"});
      }
    });

    CHECK(fake::wait_until([&] { return server.count("Say") > said + 64; }));
    server.drop();
    CHECK(fake::wait_until([&] { return session.state() != ap::ConnectionState::Connected; }));
    stop = true;
    spam.join();
    session.poll();
  }

  CHECK(fake::wait_until([&] { return session.state() == ap::ConnectionState::Connected; }));
  CHECK(server.connections() == 5);  // each round's drop met by a new connection
  session.location_checks({1001});
  CHECK(fake::wait_until(
      [&] { return server.with_room([](fake::Room& r) { return r.checked.count(1001) == 1; }); }));
}

// ---------------------------------------------------------------- a large backlog

// AddressSanitizer holds freed memory in quarantine, so under it the peak measures the sanitizer
// rather than the client; the bound holds in the builds without it (msvc-strict, native-tsan).
#ifdef __SANITIZE_ADDRESS__
constexpr bool kAddressSanitizer = true;
#elif defined(__has_feature)
#if __has_feature(address_sanitizer)
constexpr bool kAddressSanitizer = true;
#else
constexpr bool kAddressSanitizer = false;
#endif
#else
constexpr bool kAddressSanitizer = false;
#endif

#ifdef _WIN32
size_t peak_memory_kib() {
  PROCESS_MEMORY_COUNTERS pmc{};
  GetProcessMemoryInfo(GetCurrentProcess(), &pmc, sizeof pmc);
  return pmc.PeakWorkingSetSize / 1024;
}
#else
size_t peak_memory_kib() {
  rusage u{};
  getrusage(RUSAGE_SELF, &u);
#ifdef __APPLE__
  return static_cast<size_t>(u.ru_maxrss) / 1024;
#else
  return static_cast<size_t>(u.ru_maxrss);
#endif
}
#endif

double ms_since(std::chrono::steady_clock::time_point t) {
  return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t).count();
}

TEST_CASE("fake_large_backlog") {
  constexpr size_t kItems = 10000;
  TempDir const dir;
  fake::Room room = room_with(0);
  for (size_t k = 0; k < kItems; ++k) {
    // mostly other players' finds, every tenth a starting item (special location)
    room.items.push_back(
        ((k % 10) != 0U)
            ? from_other(static_cast<int64_t>(10000 + k), static_cast<int64_t>(100 + (k % 50)))
            : ap::Item{.index = 0, .item = 77, .location = -2, .player = 0, .flags = 0});
    room.items.back().index = static_cast<int64_t>(k);
  }

  fake::Server server(room);
  auto memory_before = peak_memory_kib();

  // A new save joins: the whole list is catch-up, applied 64 per frame without sleeping.
  Game g(dir.path);
  g.client.load_save(ap::SaveBinding::create());
  auto t0 = std::chrono::steady_clock::now();
  g.apply = false;
  g.client.connect(server.url(), "Player");
  CHECK(fake::wait_until([&] {
    g.frame();
    return g.client.pending_count() == kItems;
  }));

  double const to_offered = ms_since(t0);
  g.apply = true;
  auto t1 = std::chrono::steady_clock::now();
  size_t frames = 0;
  while (g.applied.size() < kItems && ms_since(t1) < 30000) {
    g.frame();
    ++frames;
  }

  double const to_apply = ms_since(t1);
  CHECK(g.applied.size() == kItems);
  CHECK(std::cmp_equal(g.client.binding().applied_count, kItems));
  CHECK(g.no_duplicates());
  CHECK(std::ranges::all_of(g.modes, [](auto m) { return m == ap::ItemBatch::Mode::CatchUp; }));
  auto save = g.client.binding();
  auto encoded = save.encode().size();

  // Reconnecting with all of it applied: the list is checked against the fingerprint again.
  auto t2 = std::chrono::steady_clock::now();
  server.drop();
  CHECK(g.run_until([&] { return server.connections() == 2 && g.connected(); }));
  g.run_for(100ms);
  double const reconnect = ms_since(t2);
  CHECK((g.client.pending_count() == 0 && g.count<ap::event::ServerRollback>() == 0));

  // Then 2,000 live items, one packet each, as fast as the server can send them.
  constexpr size_t kLive = 2000;
  auto t3 = std::chrono::steady_clock::now();
  for (size_t k = 0; k < kLive; ++k) {
    server.give({from_other(static_cast<int64_t>(50000 + k), 300)});
  }
  CHECK(g.run_until([&] { return g.applied.size() == kItems + kLive; }, 60s));
  double const live = ms_since(t3);
  CHECK(g.no_duplicates());

  // A reloaded save with the whole list: the load and the check on connect.
  auto t4 = std::chrono::steady_clock::now();
  {
    Game again(dir.path);
    again.client.load_save(g.client.binding());
    again.client.connect(server.url(), "Player");
    CHECK(again.run_until([&] { return again.connected(); }));
    again.run_for(50ms);
    CHECK((again.client.pending_count() == 0 && again.applied.empty()));
  }
  double const reload = ms_since(t4);
  auto memory_after = peak_memory_kib();

  std::printf(
      "  backlog of %zu: offered %.0f ms after connect(), applied in %.0f ms (%zu frames of 64, "
      "%.1f us/frame); reconnect %.0f ms; %zu live packets %.0f ms; reload and connect %.0f ms; "
      "binding %zu bytes; peak memory %zu -> %zu KiB\n",
      kItems, to_offered, to_apply, frames,
      (frames != 0U) ? to_apply * 1000 / static_cast<double>(frames) : 0.0, reconnect, kLive, live,
      reload, encoded, memory_before, memory_after);

  CHECK(to_offered < 5000);
  CHECK(to_apply < 5000);
  CHECK(live < 30000);
  if (!kAddressSanitizer) CHECK(memory_after - memory_before < size_t{256} * 1024);
}

// ---------------------------------------------------------------- malformed packets

TEST_CASE("fake_malformed_and_unexpected_packets") {
  TempDir const dir;
  fake::Server server(room_with(3));
  auto save = bound_save(server, dir.path);
  Game g(dir.path);
  g.client.load_save(save);
  g.client.connect(server.url(), "Player");
  CHECK(g.run_until([&] { return g.connected(); }));
  g.run_for(200ms);

  // Reported: apclientpp reports it ("onmessage() error") and drops the rest of the packet.
  // Dropped: the session drops the message before apclientpp reads it, which it can't do safely.
  enum class Outcome : std::uint8_t { Read, Reported, Dropped };
  struct Case {
    std::string text;
    Outcome outcome;
  };
  std::vector<Case> const cases = {
      {.text = "this is not json", .outcome = Outcome::Reported},
      {.text = R"({"cmd":"PrintJSON"})",
       .outcome = Outcome::Reported},  // an object, not a list of commands
      {.text = "[]", .outcome = Outcome::Read},
      {.text = "[1, 2, 3]", .outcome = Outcome::Reported},
      {.text = R"([{"cmd":"NoSuchCommand","x":1}])", .outcome = Outcome::Read},
      {.text = R"([{"nocmd":1}])", .outcome = Outcome::Reported},
      {.text = R"([{"cmd":42}])", .outcome = Outcome::Reported},
      {.text = R"([{"cmd":"ReceivedItems"}])", .outcome = Outcome::Reported},
      {.text = R"([{"cmd":"ReceivedItems","index":"3","items":[]}])", .outcome = Outcome::Reported},
      {.text =
           R"([{"cmd":"ReceivedItems","index":3,"items":[{"item":"x","location":1,"player":2}]}])",
       .outcome = Outcome::Reported},
      {.text = R"([{"cmd":"ReceivedItems","index":3,"items":[{"location":1,"player":2}]}])",
       .outcome = Outcome::Dropped},
      {.text = R"([{"cmd":"ReceivedItems","index":3,"items":{"a":{"item":1,"player":2}}}])",
       .outcome = Outcome::Dropped},
      {.text = R"([{"cmd":"ReceivedItems","index":3,"items":{"a":1}}])",
       .outcome = Outcome::Reported},
      {.text = R"([{"cmd":"ReceivedItems","index":3,"items":[]}])", .outcome = Outcome::Read},
      {.text =
           R"([{"cmd":"ReceivedItems","index":-5,"items":[{"item":1,"location":1,"player":2}]}])",
       .outcome = Outcome::Read},
      {.text = R"([{"cmd":"LocationInfo","locations":5}])", .outcome = Outcome::Reported},
      {.text = R"([{"cmd":"LocationInfo"}])", .outcome = Outcome::Read},
      {.text = R"([{"cmd":"LocationInfo","locations":[{"item":1,"location":1}]}])",
       .outcome = Outcome::Dropped},
      {.text = R"([{"cmd":"RoomUpdate","checked_locations":"x"}])", .outcome = Outcome::Reported},
      {.text = R"([{"cmd":"RoomUpdate","checked_locations":[1001.5]}])", .outcome = Outcome::Read},
      {.text = R"([{"cmd":"PrintJSON","data":"x"}])", .outcome = Outcome::Reported},
      {.text = R"([{"cmd":"PrintJSON","data":[{"type":"item_id","text":5}]}])",
       .outcome = Outcome::Reported},
      {.text = R"([{"cmd":"PrintJSON"}])", .outcome = Outcome::Read},
      {.text = R"([{"cmd":"Retrieved","keys":5}])",
       .outcome = Outcome::Read},  // passed on, as a key ""
      {.text = R"([{"cmd":"Retrieved"}])", .outcome = Outcome::Read},
      {.text = R"([{"cmd":"SetReply"}])", .outcome = Outcome::Read},
      {.text = R"([{"cmd":"Bounced","data":1,"games":"x"}])", .outcome = Outcome::Reported},
      {.text = R"([{"cmd":"DataPackage","data":{"games":{"Test Game":{"item_name_to_id":5}}}}])",
       .outcome = Outcome::Dropped},
      {.text = R"([{"cmd":"InvalidPacket","type":"cmd","text":"x"}])", .outcome = Outcome::Read},
  };
  auto logs_with = [&](const char* text) {
    return std::count_if(g.events.begin(), g.events.end(), [&](const ap::Event& e) {
      const auto* l = std::get_if<ap::event::Log>(&e);
      return l && l->text.find(text) != std::string::npos;
    });
  };
  for (const auto& c : cases) {
    auto errors = logs_with("onmessage() error");
    auto drops = logs_with("dropped a server message apclientpp can't read safely");

    server.send_text(c.text);
    // a valid packet behind it, to know it was handled
    server.send(json::array({{{"cmd", "PrintJSON"},
                              {"type", "Chat"},
                              {"message", c.text},
                              {"data", json::array({{{"text", "marker"}}})}}}));

    bool const seen = g.run_until(
        [&] {
          for (const auto& e : g.events) {
            if (const auto* p = std::get_if<ap::event::PrintJSON>(&e); p && p->message == c.text)
              return true;
          }
          return false;
        },
        5s);

    bool const reported = logs_with("onmessage() error") > errors;
    bool const dropped = logs_with("dropped a server message apclientpp can't read safely") > drops;
    bool const as_expected =
        reported == (c.outcome == Outcome::Reported) && dropped == (c.outcome == Outcome::Dropped);
    if (!seen || !as_expected) {
      std::printf("  case %s: %s, %s, %s\n", c.text.c_str(), seen ? "handled" : "NOT handled",
                  reported ? "reported" : "not reported", dropped ? "dropped" : "not dropped");
    }
    CHECK(seen);
    CHECK(as_expected);
  }
  // Still the same session, still in step: a new item arrives and is applied once.
  CHECK((server.connections() == 2 && g.connected()));
  CHECK((g.client.binding().applied_count == 3 && g.client.pending_count() == 0));

  server.give({from_other(2100, 900)});
  CHECK(g.run_until([&] { return g.client.binding().applied_count == 4; }));
  CHECK(g.count<ap::event::ServerRollback>() == 0);
  CHECK(g.no_duplicates());
}

// A cached data package is used while its checksum matches; one without its name tables (which
// apclientpp can't read safely) is fetched again instead.
TEST_CASE("fake_cached_data_package_without_names_is_fetched_again") {
  TempDir const dir;
  fake::Server server(room_with(3));
  auto save = bound_save(server, dir.path);
  auto config = Game::config(dir.path);
  config.cache_dir = dir.path / "cache";
  auto fetches = [&] {
    auto requests = server.commands("GetDataPackage");
    return std::ranges::count_if(requests, [](const json& c) {
      return std::ranges::count(c.value("games", std::vector<std::string>{}), "Test Game") > 0;
    });
  };
  auto fetched_on_connect = [&] {
    auto before = fetches();
    Game g(config);
    g.client.load_save(save);
    g.client.connect(server.url(), "Player");
    CHECK(g.run_until([&] { return g.connected(); }));
    g.run_for(200ms);
    return fetches() > before;
  };

  REQUIRE(fetched_on_connect());
  fs::path package;
  for (const auto& entry : fs::directory_iterator(config.cache_dir)) {
    if (entry.path().filename().string().starts_with("datapackage-Test")) package = entry.path();
  }
  REQUIRE(!package.empty());

  CHECK(!fetched_on_connect());

  auto j = json::parse(std::ifstream(package));
  j.erase("location_name_to_id");
  std::ofstream(package) << j.dump();
  CHECK(fetched_on_connect());
}

TEST_CASE("fake_out_of_order_item_indexes") {
  TempDir const dir;
  fake::Server server(room_with(3));
  auto save = bound_save(server, dir.path);

  Game g(dir.path);
  g.client.load_save(save);
  g.client.connect(server.url(), "Player");
  CHECK(g.run_until([&] { return g.connected(); }));
  g.run_for(200ms);
  auto syncs = server.count("Sync");

  // A gap: entries 3 and 4 are on the server, but only entry 4 is sent. The client asks for
  // the whole list (Sync) instead of guessing.
  server.with_room([](fake::Room& r) {
    for (int k = 0; k < 2; ++k) {
      r.items.push_back(from_other(2200 + k, 800 + k));
      r.items.back().index = static_cast<int64_t>(r.items.size() - 1);
    }
  });
  server.send(
      json::array({server.with_room([&](fake::Room&) { return server.received_items(4); })}));
  CHECK(g.run_until([&] { return g.client.binding().applied_count == 5; }));
  CHECK(server.count("Sync") == syncs + 1);

  // An overlap: entries 3..5 again, with one new one: only the new one counts.
  server.with_room([](fake::Room& r) {
    r.items.push_back(from_other(2300, 850));
    r.items.back().index = static_cast<int64_t>(r.items.size() - 1);
  });
  server.send(
      json::array({server.with_room([&](fake::Room&) { return server.received_items(3); })}));
  CHECK(g.run_until([&] { return g.client.binding().applied_count == 6; }));
  g.run_for(200ms);
  CHECK(g.client.binding().applied_count == 6);

  // The same packet twice: nothing new.
  auto again = server.with_room([&](fake::Room&) { return server.received_items(5); });
  server.send(json::array({again}));
  server.send(json::array({again}));
  g.run_for(300ms);

  CHECK(g.client.binding().applied_count == 6);
  CHECK(g.applied.size() == 3);
  CHECK(g.count<ap::event::ServerRollback>() == 0);
  CHECK(g.no_duplicates());
}

TEST_CASE("fake_room_info_again_mid_session") {
  TempDir const dir;
  fake::Server server(room_with(3));
  auto save = bound_save(server, dir.path);

  Game g(dir.path);
  g.client.load_save(save);
  g.client.connect(server.url(), "Player");
  CHECK(g.run_until([&] { return g.connected(); }));

  server.send(json::array({server.with_room([&](fake::Room&) { return server.room_info(); })}));
  CHECK(fake::wait_until([&] { return server.count("Connect") == 2; }));

  server.give({from_other(2100, 900)});
  CHECK(g.run_until([&] { return g.client.binding().applied_count == 4; }));
  g.run_for(200ms);
  CHECK(g.no_duplicates());
  CHECK(g.count<ap::event::ServerRollback>() == 0);
}

// A Connected that apclientpp can't read leaves the connection unusable, not the client broken:
// the slot doesn't count as connected, nothing is sent for it, and the next connection works.
TEST_CASE("fake_broken_connected_packet") {
  TempDir const dir;
  fake::Server server(room_with(3));
  auto save = bound_save(server, dir.path);
  std::atomic<bool> broken{true};
  server.set_hook([&](fake::Conn& c, const json& command) {
    if (!broken || command.value("cmd", "") != "Connect") return false;
    c.send(json::array({{{"cmd", "Connected"}, {"team", 0}, {"slot", 1}}}));  // no players, ...
    return true;
  });

  Game g(dir.path);
  g.client.load_save(save);
  g.client.connect(server.url(), "Player");
  CHECK(g.run_until([&] { return g.logged("onmessage() error"); }));
  g.run_for(300ms);
  CHECK((!g.connected() && g.count<ap::event::Connected>() == 0));
  CHECK(g.client.check(1001) == ap::CheckResult::SavedOffline);

  broken = false;
  server.drop();
  CHECK(g.run_until([&] { return g.connected(); }));
  CHECK(fake::wait_until([&] { return checks_sent(server, 1001) >= 1; }));
}

// MultiServer sends Connected and the item list in one message, and the library takes the list
// that comes with Connected as complete. A server that sends the list later makes a bound save's
// rollback show until a full list arrives (the re-sync probe's Sync asks for one at once), with
// no items meanwhile; then everything is as before.
TEST_CASE("fake_connected_and_items_in_separate_messages") {
  TempDir const dir;
  fake::Server server(room_with(5));
  auto save = bound_save(server, dir.path);
  server.give({from_other(2100, 900), from_other(2101, 901)});

  server.set_hook([&](fake::Conn& c, const json& command) {
    if (command.value("cmd", "") != "Connect") return false;
    auto list = server.with_room([](fake::Room& r) { return std::exchange(r.items, {}); });
    server.answer(c, command);  // Connected alone: the room's list is empty for a moment
    server.with_room([&](fake::Room& r) { r.items = list; });
    return true;
  });

  Game g(dir.path);
  g.client.load_save(save);
  g.client.connect(server.url(), "Player");
  CHECK(g.run_until([&] { return g.count<ap::event::ServerRollback>() == 1; }));
  server.send(
      json::array({server.with_room([&](fake::Room&) { return server.received_items(0); })}));
  CHECK(g.run_until([&] { return g.count<ap::event::ServerRollbackResolved>() == 1; }));
  CHECK(g.run_until([&] { return g.client.binding().applied_count == 7; }));

  g.run_for(200ms);
  CHECK((g.applied.size() == 2 && g.applied.contains(5) && g.applied.contains(6)));
  CHECK(g.count<ap::event::ServerRollback>() == 1);
  CHECK(g.no_duplicates());
}

}  // namespace
