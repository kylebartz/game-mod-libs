// Copyright 2026 Kyle Bartz
// SPDX-License-Identifier: MIT

// The client against a scripted fake server (fake_server.h): the rules SPEC.md states for a
// server that misbehaves on purpose: rollbacks, a re-sync that waits for the server, dropped
// connections at awkward moments, a large backlog, malformed packets, and binding.
//
// Each test has its own server (127.0.0.1, an ephemeral port) and its own folder for check logs
// and caches. `Game` stands in for a game: it polls the client every frame, answers bind
// proposals, applies items with a budget, and counts every grant so duplicates show.
#include "archipelago/tests/fake_server.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cinttypes>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <functional>
#include <ios>
#include <iterator>
#include <map>
#include <memory>
#include <new>
#include <optional>
#include <random>
#include <ranges>
#include <semaphore>
#include <sstream>
#include <stdexcept>
#include <string>
#include <system_error>
#include <thread>
#include <utility>
#include <variant>
#include <vector>

#include "doctest/doctest.h"

#include "archipelago/tests/client_test_access.h"
#include "gml/archipelago/check_log.h"
#include "gml/archipelago/client.h"
#include "gml/archipelago/item_list_cache.h"
#include "gml/archipelago/items.h"
#include "gml/archipelago/location_cache.h"
#include "gml/archipelago/session.h"

#ifdef _WIN32

#include <windows.h>
// after windows.h
#include <psapi.h>
#else
#include <sys/resource.h>
#endif

namespace gml::archipelago {

struct SessionTestAccess {
  static Session WithHooks(SessionConfig config, std::function<bool(SessionEvent&)> event,
                           std::function<void()> before_progress = {}) {
    return Session(std::move(config), Session::Hooks{.event = std::move(event),
                                                     .slot = {},
                                                     .tick = {},
                                                     .before_progress = std::move(before_progress),
                                                     .before_probe = {},
                                                     .before_dispatch_progress = {},
                                                     .before_disconnect = {},
                                                     .before_disconnect_event = {}});
  }
};

}  // namespace gml::archipelago

namespace {

namespace ap = gml::archipelago;
namespace fs = std::filesystem;
using fake::json;

constexpr int kSelf = 1, kOther = 2;

// std-exception: style -- A dependency fault must throw to exercise production catch paths.
void InjectFailure() { throw std::runtime_error("injected Archipelago fault"); }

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
ap::Item FromOther(int64_t location, int64_t item) {
  return {.index = 0, .item = item, .location = location, .player = kOther, .flags = 0};
}

// Gives the room's slot `count` locations from 1001 (odd ones hold another player's item, even
// ones our own).
void AddLocations(fake::Room& r, size_t count) {
  for (size_t k = 0; k < count; ++k) {
    auto id = static_cast<int64_t>(1001 + k);
    r.locations[id] = {.item = static_cast<int64_t>(500 + k),
                       .receiver = ((id % 2) != 0) ? kOther : kSelf,
                       .flags = 0};
  }
}

// A room whose slot has 10 locations (AddLocations) and `items` items found by the other player.
fake::Room RoomWith(size_t items) {
  fake::Room r;
  AddLocations(r, 10);

  for (size_t k = 0; k < items; ++k) {
    r.items.push_back(FromOther(static_cast<int64_t>(2001 + k), static_cast<int64_t>(100 + k)));
    r.items.back().index = static_cast<int64_t>(k);
  }
  return r;
}

template <typename E>
size_t CountOf(const std::vector<ap::Event>& events) {
  return static_cast<size_t>(std::count_if(events.begin(), events.end(), [](const ap::Event& e) {
    return std::holds_alternative<E>(e);
  }));
}

struct Game {
  enum class Bind : uint8_t { kConfirm, kDecline, kIgnore };

  explicit Game(const fs::path& dir) : client(MakeConfig(dir)) {}
  explicit Game(const ap::Config& c) : client(c) {}
  Game(ap::Config config, std::function<void(ap::ClientTestAccess::Operation)> faults)
      : client(ap::ClientTestAccess::WithFaults(std::move(config), std::move(faults))) {}
  static ap::Config MakeConfig(const fs::path& dir) {
    ap::Config c;
    c.game = "Test Game";
    c.mod_version = "test-1";
    c.check_log_dir = dir;
    return c;
  }

  ap::Client client;
  std::vector<ap::Event> events;
  Bind bind = Bind::kConfirm;
  bool apply = true;
  size_t budget = 64;
  std::map<int64_t, int> applied;                  // server entry index -> times applied
  std::map<std::pair<int, int64_t>, int> granted;  // (finder, location) -> times given
  std::vector<ap::ItemBatch::Mode> modes;          // of every batch
  size_t refused_reports = 0;                      // mark_* calls the client rejected

  void Frame() {
    for (auto& e : client.Poll()) {
      if (std::holds_alternative<ap::event::BindProposed>(e)) {
        if (bind == Bind::kConfirm) client.ConfirmBind();
        if (bind == Bind::kDecline) client.DeclineBind();
      }
      events.push_back(std::move(e));
    }

    if (!apply) return;
    auto batch = client.PendingItems(budget);
    if (!batch.items.empty()) modes.push_back(batch.mode);
    for (const auto& item : batch.items) {
      bool ok = false;
      if (batch.mode == ap::ItemBatch::Mode::kFound) {
        ok = client.MarkFound(item.location);
      } else {
        ok = client.MarkApplied(item.index);
        if (ok) ++applied[item.index];
      }
      if (!ok) ++refused_reports;
      if (ok && item.location > 0) ++granted[{item.player, item.location}];
    }
  }
  bool RunUntil(const std::function<bool()>& pred,
                std::chrono::milliseconds timeout = std::chrono::seconds(15)) {
    auto end = std::chrono::steady_clock::now() + timeout;
    for (;;) {
      Frame();
      if (pred()) return true;
      if (std::chrono::steady_clock::now() >= end) return false;
      // NOLINTNEXTLINE(bugprone-unsafe-functions) -- a game's frame: nothing to block on
      std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
  }
  void RunFor(std::chrono::milliseconds d) {
    RunUntil([] { return false; }, d);
  }
  template <typename E>
  [[nodiscard]] size_t Count() const {
    return CountOf<E>(events);
  }
  template <typename E>
  [[nodiscard]] const E* Last() const {
    for (const auto& event : std::ranges::reverse_view(events)) {
      if (auto* e = std::get_if<E>(&event)) return e;
    }
    return nullptr;
  }
  [[nodiscard]] ap::event::BindProposed LastProposal() const {
    const auto* proposal = Last<ap::event::BindProposed>();
    REQUIRE(proposal != nullptr);
    return proposal != nullptr ? *proposal : ap::event::BindProposed{};
  }
  [[nodiscard]] bool IsConnected() const {
    return client.State() == ap::ConnectionState::kConnected;
  }
  // Every server entry applied once, every real location's item given once.
  [[nodiscard]] bool NoDuplicates() const {
    for (const auto& [index, n] : applied) {
      if (n != 1) {
        std::printf("  entry %" PRId64 " applied %d times\n", index, n);
        return false;
      }
    }

    for (const auto& [key, n] : granted) {
      if (n != 1) {
        std::printf("  location %" PRId64 " of player %d given %d times\n", key.second, key.first,
                    n);
        return false;
      }
    }
    return refused_reports == 0;
  }
  [[nodiscard]] bool Logged(const std::string& text) const {
    for (const auto& e : events) {
      if (const auto* l = std::get_if<ap::event::Log>(&e);
          (l != nullptr) && l->text.find(text) != std::string::npos) {
        return true;
      }
    }
    return false;
  }
};

// A save bound to the fake room's slot, made by a first session that applied the whole list.
ap::SaveBinding BoundSave(fake::Server& server, const fs::path& dir) {
  Game g(dir);
  g.client.LoadSave(ap::SaveBinding::Create());
  g.client.Connect(server.Url(), "Player");

  auto n = server.WithRoom([](fake::Room& r) { return static_cast<int64_t>(r.items.size()); });
  bool const ok = g.RunUntil([&] {
    return g.client.Binding().Bound() && g.client.Binding().applied_count == n &&
           g.client.PendingCount() == 0;
  });

  CHECK(ok);
  CHECK(g.NoDuplicates());
  return g.client.Binding();
}

bool HasLocation(const json& command, int64_t id) {
  auto locations = command.value("locations", std::vector<int64_t>{});
  return std::ranges::find(locations, id) != locations.end();
}

size_t ChecksSent(const fake::Server& s, int64_t id) {
  size_t n = 0;
  for (const auto& c : s.Commands("LocationChecks")) n += HasLocation(c, id) ? 1U : 0U;
  return n;
}

// ---------------------------------------------------------------- binding

TEST_CASE("fake_bind_confirm_merges_unbound_checks") {
  TempDir const dir;
  fake::Server server(RoomWith(3));
  Game g(dir.path);
  auto save = ap::SaveBinding::Create();
  g.client.LoadSave(save);

  CHECK(g.client.Check(1001) == ap::CheckResult::kSavedUnbound);  // played offline first

  g.bind = Game::Bind::kIgnore;
  g.client.Connect(server.Url(), "Player");
  CHECK(g.RunUntil([&] { return g.Count<ap::event::BindProposed>() == 1; }));
  if (const auto* p = g.Last<ap::event::BindProposed>()) {
    CHECK(p->slot == kSelf);
    CHECK_EQ(p->slot_name, "Player");
    CHECK_EQ(p->unbound_checks, 1);
  }

  // Nothing of the unbound save goes out, and no items come in, before the player confirms.
  g.RunFor(std::chrono::milliseconds(300));
  CHECK_EQ(ChecksSent(server, 1001), 0);
  CHECK(g.applied.empty());
  CHECK(!g.client.Binding().Bound());

  g.client.ConfirmBind();
  CHECK(g.RunUntil([&] { return g.applied.size() == 3; }));
  CHECK(g.Count<ap::event::SaveBound>() == 1);
  if (const auto* b = g.Last<ap::event::SaveBound>()) CHECK_EQ(b->merged_checks, 1);
  CHECK(fake::WaitUntil([&] { return ChecksSent(server, 1001) >= 1; }));
  CHECK(g.RunUntil([&] { return g.Count<ap::event::CheckConfirmed>() == 1; }));

  auto b = g.client.Binding();
  CHECK(b.Bound());
  CHECK(b.seed == server.WithRoom([](fake::Room& r) { return r.seed; }));
  CHECK(b.slot == kSelf);
  CHECK_EQ(b.applied_count, 3);
  CHECK(std::ranges::all_of(g.modes, [](auto m) { return m == ap::ItemBatch::Mode::kCatchUp; }));
  CHECK(!fs::exists(dir.path / ap::CheckLog::UnboundFileName(save.save_id)));
  CHECK(fs::exists(dir.path / ap::CheckLog::MergedFileName(save.save_id, b.seed, b.slot)));
  CHECK(g.NoDuplicates());
}

TEST_CASE("fake_checked_disconnect_preserves_the_proposal_on_queue_failure") {
  using Operation = ap::ClientTestAccess::Operation;
  TempDir const dir;
  fake::Server const server(RoomWith(0));
  bool fail_disconnect = true;
  Game g(Game::MakeConfig(dir.path), [&](Operation op) {
    if (op == Operation::kDisconnect && fail_disconnect) InjectFailure();
  });
  g.bind = Game::Bind::kIgnore;
  g.client.LoadSave(ap::SaveBinding::Create());
  g.client.Connect(server.Url(), "Player");
  REQUIRE(g.RunUntil([&] { return g.Count<ap::event::BindProposed>() == 1; }));
  const auto proposal = g.LastProposal().proposal_id;

  CHECK_FALSE(g.client.RequestDisconnect());
  CHECK(g.client.State() == ap::ConnectionState::kConnected);
  REQUIRE(g.client.AnswerBind(proposal, ap::BindDecision::kConfirm));

  fail_disconnect = false;
  REQUIRE(g.client.RequestDisconnect());
  REQUIRE(g.RunUntil([&] { return g.Count<ap::event::Disconnected>() == 1; }));
}

TEST_CASE("fake_proposal_failure_does_not_reuse_the_previous_id") {
  using Operation = ap::ClientTestAccess::Operation;
  TempDir const dir;
  fake::Server const server(RoomWith(0));
  std::atomic_bool fail_proposal{false};
  Game g(Game::MakeConfig(dir.path), [&](Operation op) {
    if (op == Operation::kPropose && fail_proposal.load()) InjectFailure();
  });
  g.bind = Game::Bind::kIgnore;
  g.client.LoadSave(ap::SaveBinding::Create());
  g.client.Connect(server.Url(), "Player");
  REQUIRE(g.RunUntil([&] { return g.Count<ap::event::BindProposed>() == 1; }));
  const auto old_id = g.LastProposal().proposal_id;

  fail_proposal = true;
  g.client.LoadSave(ap::SaveBinding::Create());
  CHECK_FALSE(g.client.AnswerBind(old_id, ap::BindDecision::kConfirm));
  CHECK_FALSE(g.client.Binding().Bound());
  CHECK(g.client.Check(1001) == ap::CheckResult::kSavedUnbound);

  fail_proposal = false;
  g.client.Connect(server.Url(), "Player");
  REQUIRE(g.RunUntil([&] { return g.Count<ap::event::BindProposed>() == 2; }));
  REQUIRE(g.client.AnswerBind(g.LastProposal().proposal_id, ap::BindDecision::kConfirm));
  g.client.Say("after the binding replay");
  REQUIRE(fake::WaitUntil([&] { return server.Count("Say") == 1; }));
  CHECK_EQ(ChecksSent(server, 1001), 1U);
}

TEST_CASE("fake_failed_replacement_load_retires_the_previous_proposal") {
  using Operation = ap::ClientTestAccess::Operation;
  TempDir const dir;
  fake::Server const server(RoomWith(0));
  bool fail_load = false;
  Game g(Game::MakeConfig(dir.path), [&](Operation op) {
    if (op == Operation::kLoadSave && fail_load) InjectFailure();
  });
  g.bind = Game::Bind::kIgnore;
  g.client.LoadSave(ap::SaveBinding::Create());
  CHECK(g.client.Check(1001) == ap::CheckResult::kSavedUnbound);
  g.client.Connect(server.Url(), "Player");
  REQUIRE(g.RunUntil([&] { return g.Count<ap::event::BindProposed>() == 1; }));
  const auto old_id = g.LastProposal().proposal_id;

  auto replacement = ap::SaveBinding::Create();
  replacement.applied_count = 1;
  replacement.held.push_back({.index = 0, .kind = ap::HoldKind::kTemporary, .reason = "fixture"});
  fail_load = true;
  g.client.LoadSave(replacement);
  CHECK_FALSE(g.client.AnswerBind(old_id, ap::BindDecision::kConfirm));
  CHECK(g.client.Binding().save_id.empty());
  CHECK(g.client.Check(1002) == ap::CheckResult::kNoSave);

  fail_load = false;
  g.client.LoadSave(replacement);
  REQUIRE(g.RunUntil([&] { return g.Count<ap::event::BindProposed>() == 2; }));
  CHECK_EQ(g.client.Binding().save_id, replacement.save_id);
}

TEST_CASE("fake_failed_bound_attachment_does_not_leave_a_character_loaded") {
  using Operation = ap::ClientTestAccess::Operation;
  TempDir const dir;
  fake::Server server(RoomWith(2));
  auto bound = BoundSave(server, dir.path);
  bound.held.push_back({.index = 0, .kind = ap::HoldKind::kTemporary, .reason = "fixture"});
  std::optional<Operation> phase;
  SUBCASE("replacement preparation") { phase = Operation::kLoadSave; }
  SUBCASE("bound save attachment") { phase = Operation::kAttachSave; }
  REQUIRE(phase);
  std::atomic_bool fail{false};
  Game g(Game::MakeConfig(dir.path), [&](Operation op) {
    if (op == *phase && fail.load()) InjectFailure();
  });
  g.apply = false;
  g.client.LoadSave(bound);
  g.client.Connect(server.Url(), "Player");
  REQUIRE(g.RunUntil([&] { return g.Count<ap::event::Connected>() == 1; }));
  REQUIRE(g.client.Received(1));
  REQUIRE(g.client.HeldItems().size() == 1);

  server.WithRoom([](fake::Room& room) { room.items.resize(1); });
  server.Send(json::array({server.WithRoom([&](fake::Room&) { return server.ReceivedItems(0); })}));
  REQUIRE(g.RunUntil([&] { return g.client.InServerRollback(); }));

  fail = true;
  g.client.LoadSave(bound);
  CHECK_FALSE(g.client.Received(1));
  CHECK(g.client.HeldItems().empty());
  CHECK_FALSE(g.client.InServerRollback());
  CHECK(g.client.Binding().save_id.empty());
  CHECK(g.client.Check(1001) == ap::CheckResult::kNoSave);
}

TEST_CASE("fake_failed_attachment_retains_the_previous_unwritten_check") {
  using Operation = ap::ClientTestAccess::Operation;
  TempDir const dir;
  const auto path = dir.path / "checks";
  const auto backup = dir.path / "saved";
  std::atomic_bool fail_attachment{false};
  Game g(Game::MakeConfig(path), [&](Operation op) {
    if (op == Operation::kAttachSave && fail_attachment.load()) InjectFailure();
  });

  const auto first = ap::SaveBinding::Create();
  g.client.LoadSave(first);
  fs::rename(path, backup);
  {
    std::ofstream const obstacle(path);
  }
  REQUIRE(g.client.Check(1001) == ap::CheckResult::kSavedUnbound);

  auto second = ap::SaveBinding::Create();
  second.seed = "some room";
  second.slot = 1;
  second.slot_name = "Player";
  fail_attachment = true;
  g.client.LoadSave(second);
  CHECK(g.client.Binding().save_id.empty());

  REQUIRE(fs::remove(path));
  fs::rename(backup, path);
  const auto unbound = path / ap::CheckLog::UnboundFileName(first.save_id);
  REQUIRE(fake::WaitUntil([&] {
    std::ifstream const input(unbound);
    std::stringstream bytes;
    bytes << input.rdbuf();
    return !ap::CheckLog::Parse(bytes.str()).entries.empty();
  }));
  fail_attachment = false;
  g.client.LoadSave(first);
  CHECK(g.client.Collected(1001));
}

TEST_CASE("fake_connection_recovers_from_location_cache_failure") {
  using Operation = ap::ClientTestAccess::Operation;
  TempDir const dir;
  fake::Server const server(RoomWith(0));
  auto config = Game::MakeConfig(dir.path);
  config.confirm_bind = false;
  std::atomic_bool fail_cache{true};
  Game g(std::move(config), [&](Operation op) {
    if (op == Operation::kLoadLocations && fail_cache.exchange(false)) InjectFailure();
  });

  g.client.LoadSave(ap::SaveBinding::Create());
  CHECK(g.client.Check(1001) == ap::CheckResult::kSavedUnbound);

  g.client.Connect(server.Url(), "Player");

  REQUIRE(g.RunUntil([&] { return g.Count<ap::event::SaveBound>() == 1; }));
  CHECK(fake::WaitUntil([&] { return ChecksSent(server, 1001) >= 1; }));
  CHECK(g.RunUntil([&] { return g.client.Lookup(1001).has_value(); }));
  CHECK(std::ranges::any_of(g.events, [](const ap::Event& event) {
    const auto* log = std::get_if<ap::event::Log>(&event);
    return log && log->level == ap::event::Log::Level::kError;
  }));
}

TEST_CASE("fake_failed_cache_lookup_does_not_request_another_rooms_package") {
  using Operation = ap::ClientTestAccess::Operation;
  TempDir const dir;
  fake::Server const server(RoomWith(0));
  auto old_save = ap::SaveBinding::Create();
  old_save.seed = "a previous room";
  old_save.slot = 7;
  old_save.slot_name = "Old slot";
  ap::LocationCache old_cache;
  (void)old_cache.Load(dir.path / ap::LocationCache::FileName(old_save.seed, old_save.slot),
                       old_save.seed, old_save.slot);
  ap::LocationContents entry;
  entry.location = 1001;
  entry.game = "Unrelated Game";
  std::string error;
  REQUIRE(old_cache.Store({entry}, error));

  std::atomic_bool fail_cache{false};
  Game g(Game::MakeConfig(dir.path), [&](Operation op) {
    if (op == Operation::kLoadLocations && fail_cache.load()) InjectFailure();
  });
  g.bind = Game::Bind::kIgnore;
  g.client.LoadSave(old_save);
  REQUIRE(g.client.Lookup(1001));
  g.client.LoadSave(ap::SaveBinding::Create());

  fail_cache = true;
  g.client.Connect(server.Url(), "Player");
  REQUIRE(g.RunUntil([&] {
    return std::ranges::count_if(g.events, [](const ap::Event& event) {
             const auto* log = std::get_if<ap::event::Log>(&event);
             return log && log->level == ap::event::Log::Level::kError;
           }) >= 2;
  }));
  g.client.Say("after the new room scout");
  REQUIRE(fake::WaitUntil([&] { return server.Count("Say") == 1; }));

  const auto requests = server.Commands("GetDataPackage");
  CHECK_FALSE(std::ranges::any_of(requests, [](const json& command) {
    const auto games = command.value("games", std::vector<std::string>{});
    return std::ranges::find(games, "Unrelated Game") != games.end();
  }));
}

TEST_CASE("fake_package_name_failure_releases_deferred_confirmations") {
  using Operation = ap::ClientTestAccess::Operation;
  TempDir const dir;
  bool scouted = false;
  std::vector<json> pending;
  fake::Server server(RoomWith(0));
  const auto save = BoundSave(server, dir.path);
  auto config = Game::MakeConfig(dir.path);
  config.cache_dir = dir.path / "fresh-cache";
  bool fail_fallback = false;
  SUBCASE("known fallback name") {}
  SUBCASE("fallback fails too") { fail_fallback = true; }
  std::atomic_size_t package_faults{0};
  Game g(std::move(config), [&](Operation op) {
    if (op == Operation::kPackageNames) {
      ++package_faults;
      InjectFailure();
    }
    if (op == Operation::kFallbackName && fail_fallback) InjectFailure();
  });
  server.SetHook([&](fake::Conn& connection, const json& command) {
    const auto kind = command.value("cmd", "");
    if (!scouted && kind == "GetDataPackage") {
      pending.push_back(command);
      return true;
    }
    if (!scouted && kind == "LocationScouts") {
      scouted = true;
      server.Answer(connection, command);
      for (const auto& package : pending) server.Answer(connection, package);
      return true;
    }
    return false;
  });

  g.client.LoadSave(save);
  REQUIRE(g.client.Check(1002) == ap::CheckResult::kSavedOffline);

  g.client.Connect(server.Url(), "Player");

  REQUIRE(g.RunUntil([&] { return g.Count<ap::event::CheckConfirmed>() == 1; }));
  CHECK(std::ranges::any_of(g.events, [](const ap::Event& event) {
    const auto* log = std::get_if<ap::event::Log>(&event);
    return log && log->level == ap::event::Log::Level::kError;
  }));
  const auto* confirmation = g.Last<ap::event::CheckConfirmed>();
  REQUIRE(confirmation);
  REQUIRE(confirmation->contents);
  const char* expected_name = fail_fallback ? "" : "Item 501";
  CHECK_EQ(confirmation->contents->item_name, expected_name);
  CHECK_EQ(confirmation->contents->item, 501);

  auto errors = [&] {
    return std::ranges::count_if(g.events, [](const ap::Event& event) {
      const auto* log = std::get_if<ap::event::Log>(&event);
      return log && log->level == ap::event::Log::Level::kError;
    });
  };
  const auto prior_errors = errors();
  REQUIRE_GT(package_faults.load(), 0U);
  CHECK_EQ(prior_errors, package_faults.load() + (fail_fallback ? 1U : 0U));

  const auto contents = g.client.Lookup(1002);
  g.Frame();

  REQUIRE(contents);
  CHECK_EQ(contents->item_name, expected_name);
  CHECK_EQ(contents->item, 501);
  CHECK_EQ(errors() - prior_errors, fail_fallback ? 1 : 0);
}

TEST_CASE("fake_failed_location_cache_load_keeps_its_identity") {
  using Operation = ap::ClientTestAccess::Operation;
  TempDir const dir;
  auto room_save = [](const std::string& seed, int slot) {
    auto save = ap::SaveBinding::Create();
    save.seed = seed;
    save.slot = slot;
    save.slot_name = "Player";
    return save;
  };
  const auto first = room_save("first room", 1);
  const auto second = room_save("second room", 2);
  auto store_location = [&](const ap::SaveBinding& save, int64_t item) {
    ap::LocationCache cache;
    (void)cache.Load(dir.path / ap::LocationCache::FileName(save.seed, save.slot), save.seed,
                     save.slot);
    ap::LocationContents entry;
    entry.location = 1001;
    entry.item = item;
    entry.item_name = "Fixture item";
    std::string error;
    REQUIRE(cache.Store({entry}, error));
  };
  store_location(first, 101);
  store_location(second, 202);

  std::atomic_bool fail_locations{false};
  Game g(Game::MakeConfig(dir.path), [&](Operation op) {
    if (op == Operation::kLoadLocations && fail_locations.load()) InjectFailure();
  });
  g.client.LoadSave(first);
  REQUIRE(g.client.Lookup(1001));
  CHECK_EQ(g.client.Lookup(1001)->item, 101);

  fail_locations = true;
  g.client.LoadSave(second);
  CHECK(g.client.Binding().save_id.empty());
  fail_locations = false;
  g.client.LoadSave(second);
  REQUIRE(g.client.Lookup(1001));
  CHECK_EQ(g.client.Lookup(1001)->item, 202);
}

TEST_CASE("fake_binding_failure_preserves_the_proposal_and_offline_checks") {
  TempDir const dir;
  fake::Server const server(RoomWith(0));
  using Operation = ap::ClientTestAccess::Operation;
  bool fail_binding = true;
  bool fail_connect = false;
  auto client = ap::ClientTestAccess::WithFaults(Game::MakeConfig(dir.path), [&](Operation op) {
    if (op == Operation::kConnect && fail_connect) InjectFailure();
    if (op == Operation::kBind && std::exchange(fail_binding, false)) {
      InjectFailure();
    }
  });
  const auto save = ap::SaveBinding::Create();
  client.LoadSave(save);
  REQUIRE(client.Check(1001) == ap::CheckResult::kSavedUnbound);

  client.Connect(server.Url(), "Player");
  std::optional<uint64_t> proposal;
  REQUIRE(fake::WaitUntil([&] {
    for (const auto& event : client.Poll()) {
      if (const auto* bind = std::get_if<ap::event::BindProposed>(&event)) {
        proposal = bind->proposal_id;
      }
    }
    return proposal.has_value();
  }));

  fail_connect = true;
  client.Connect(server.Url(), "Player");
  CHECK_EQ(server.Count("Connect"), 1);
  const auto connection_events = client.Poll();
  CHECK(std::ranges::any_of(connection_events, [](const ap::Event& event) {
    const auto* log = std::get_if<ap::event::Log>(&event);
    return log && log->level == ap::event::Log::Level::kError;
  }));

  REQUIRE(client.AnswerBind(*proposal, ap::BindDecision::kConfirm));
  CHECK_FALSE(client.Binding().Bound());
  CHECK(client.Collected(1001));
  CHECK(fs::exists(dir.path / ap::CheckLog::UnboundFileName(save.save_id)));
  const auto events = client.Poll();
  CHECK_EQ(CountOf<ap::event::SaveBound>(events), 0U);
  CHECK(std::ranges::any_of(events, [](const ap::Event& event) {
    const auto* log = std::get_if<ap::event::Log>(&event);
    return log && log->level == ap::event::Log::Level::kError;
  }));

  REQUIRE(client.AnswerBind(*proposal, ap::BindDecision::kConfirm));
  CHECK(client.Binding().Bound());
  client.Say("after the binding replay");
  REQUIRE(fake::WaitUntil([&] { return server.Count("Say") == 1; }));
  CHECK_EQ(ChecksSent(server, 1001), 1U);
}

TEST_CASE("fake_failed_log_merge_keeps_offline_checks_across_restart") {
  using Operation = ap::ClientTestAccess::Operation;
  TempDir const dir;
  const auto room = RoomWith(0);
  const auto save = ap::SaveBinding::Create();
  const auto unbound_path = dir.path / ap::CheckLog::UnboundFileName(save.save_id);
  const auto slot_path = dir.path / ap::CheckLog::SlotFileName(room.seed, kSelf);
  const ap::LogOwner slot{.seed = room.seed, .slot = kSelf, .slot_name = "Player", .save_id = {}};
  bool remove_duplicate = false;
  bool preserve_metadata = false;
  bool obstruct_replacement = false;
  SUBCASE("unreadable destination") { std::ofstream(slot_path) << "unreadable slot log"; }
  SUBCASE("destination replaced by a directory") { obstruct_replacement = true; }
  SUBCASE("previously logged check removed during confirmation") {
    ap::CheckLog existing;
    REQUIRE(existing.Open(slot_path, slot) == ap::CheckLog::OpenResult::kCreated);
    REQUIRE(existing.AppendCheck(1001, "2026-12-21T18:00:00Z", "test"));
    remove_duplicate = true;
  }
  SUBCASE("previously logged check replaced without changing metadata") {
    ap::CheckLog existing;
    REQUIRE(existing.Open(slot_path, slot) == ap::CheckLog::OpenResult::kCreated);
    REQUIRE(existing.AppendCheck(1001, "2026-12-21T18:00:00Z", "test"));
    remove_duplicate = true;
    preserve_metadata = true;
  }
  {
    fake::Server const server(room);
    Game g(Game::MakeConfig(dir.path), [&](Operation op) {
      if (op == Operation::kBind && remove_duplicate) {
        const auto file_size = fs::file_size(slot_path);
        const auto modified = fs::last_write_time(slot_path);
        auto contents = ap::CheckLog::FormatHeader(slot);
        if (preserve_metadata) {
          contents += ap::CheckLog::FormatEntry({.kind = ap::LogEntry::Kind::kCheck,
                                                 .location = 1002,
                                                 .time = "2026-12-21T18:00:00Z",
                                                 .mod_version = "test"});
        }
        std::ofstream(slot_path, std::ios::binary) << contents;
        if (preserve_metadata) {
          REQUIRE(fs::file_size(slot_path) == file_size);
          fs::last_write_time(slot_path, modified);
        }
      }
      if (op == Operation::kBind && obstruct_replacement) {
        REQUIRE(fs::remove(slot_path));
        REQUIRE(fs::create_directory(slot_path));
      }
    });
    g.bind = Game::Bind::kIgnore;
    g.client.LoadSave(save);
    REQUIRE(g.client.Check(1001) == ap::CheckResult::kSavedUnbound);

    g.client.Connect(server.Url(), "Player");
    REQUIRE(g.RunUntil([&] { return g.Count<ap::event::BindProposed>() == 1; }));
    REQUIRE(g.client.AnswerBind(g.LastProposal().proposal_id, ap::BindDecision::kConfirm));
    g.Frame();
    CHECK_FALSE(g.client.Binding().Bound());
    CHECK_EQ(g.Count<ap::event::SaveBound>(), 0U);
    CHECK(fs::exists(unbound_path));

    g.client.Say("after the failed merge");
    REQUIRE(fake::WaitUntil([&] { return server.Count("Say") == 1; }));
    CHECK_EQ(ChecksSent(server, 1001), 0U);
  }

  REQUIRE(fs::remove(slot_path));
  fake::Server const server(room);
  Game g(Game::MakeConfig(dir.path));
  g.client.LoadSave(save);
  CHECK(g.client.Collected(1001));
  g.client.Connect(server.Url(), "Player");
  REQUIRE(g.RunUntil([&] { return g.Count<ap::event::SaveBound>() == 1; }));
  g.client.Say("after the successful merge");
  REQUIRE(fake::WaitUntil([&] { return server.Count("Say") == 1; }));
  CHECK_EQ(ChecksSent(server, 1001), 1U);
}

TEST_CASE("fake_reloading_a_repaired_unbound_log_preserves_checks") {
  TempDir const dir;
  fake::Server const server(RoomWith(0));
  Game g(Game::MakeConfig(dir.path));
  const auto save = ap::SaveBinding::Create();
  const auto path = dir.path / ap::CheckLog::UnboundFileName(save.save_id);
  bool repair = false;
  SUBCASE("previously unreadable") {
    std::ofstream(path) << "unreadable unbound log";
    repair = true;
  }
  SUBCASE("previously readable") {}
  g.client.LoadSave(save);
  REQUIRE(g.client.Check(1001) == ap::CheckResult::kSavedUnbound);

  if (repair) REQUIRE(fs::remove(path));
  ap::CheckLog repaired;
  const ap::LogOwner owner{.seed = {}, .slot = -1, .slot_name = {}, .save_id = save.save_id};
  REQUIRE(repaired.Open(path, owner) ==
          (repair ? ap::CheckLog::OpenResult::kCreated : ap::CheckLog::OpenResult::kOpened));
  REQUIRE(repaired.AppendCheck(1002, "2026-12-21T18:00:00Z", "test"));

  g.client.UnloadSave();
  g.client.LoadSave(save);
  CHECK(g.client.Collected(1001));
  CHECK(g.client.Collected(1002));
  g.client.Connect(server.Url(), "Player");
  REQUIRE(g.RunUntil([&] { return g.Count<ap::event::BindProposed>() == 1; }));
  g.Frame();
  CHECK(g.client.Binding().Bound());
  g.client.Say("after binding the repaired log");
  REQUIRE(fake::WaitUntil([&] { return server.Count("Say") == 1; }));
  CHECK_EQ(ChecksSent(server, 1001), 1U);
  CHECK_EQ(ChecksSent(server, 1002), 1U);
}

TEST_CASE("fake_unbound_write_retries_survive_failed_reload") {
  TempDir const dir;
  const auto save = ap::SaveBinding::Create();
  const auto path = dir.path / ap::CheckLog::UnboundFileName(save.save_id);
  const auto backup = dir.path / "original.checks";
  const ap::LogOwner owner{.seed = {}, .slot = -1, .slot_name = {}, .save_id = save.save_id};
  {
    Game g(Game::MakeConfig(dir.path));
    g.client.LoadSave(save);
    fs::rename(path, backup);
    REQUIRE(fs::create_directory(path));
    REQUIRE(g.client.Check(1001) == ap::CheckResult::kSavedUnbound);
    g.client.UnloadSave();
    g.client.LoadSave(save);
    CHECK(g.client.Collected(1001));
    REQUIRE(fs::remove(path));
    fs::rename(backup, path);

    CHECK(fake::WaitUntil([&] {
      ap::CheckLog disk;
      return disk.Open(path, owner) == ap::CheckLog::OpenResult::kOpened && disk.HasCheck(1001);
    }));
  }

  Game reopened(Game::MakeConfig(dir.path));
  reopened.client.LoadSave(save);
  CHECK(reopened.client.Collected(1001));
}

TEST_CASE("fake_binding_refuses_changes_to_the_unbound_log_during_confirmation") {
  using Operation = ap::ClientTestAccess::Operation;
  TempDir const dir;
  fake::Server const server(RoomWith(0));
  const auto save = ap::SaveBinding::Create();
  const auto path = dir.path / ap::CheckLog::UnboundFileName(save.save_id);
  const ap::LogOwner owner{.seed = {}, .slot = -1, .slot_name = {}, .save_id = save.save_id};
  bool append_once = true;
  Game g(Game::MakeConfig(dir.path), [&](Operation op) {
    if (op != Operation::kBind || !std::exchange(append_once, false)) return;
    ap::CheckLog other;
    REQUIRE(other.Open(path, owner) == ap::CheckLog::OpenResult::kOpened);
    REQUIRE(other.AppendCheck(1002, "2026-12-21T18:00:00Z", "test"));
  });
  g.bind = Game::Bind::kIgnore;
  g.client.LoadSave(save);
  REQUIRE(g.client.Check(1001) == ap::CheckResult::kSavedUnbound);
  g.client.Connect(server.Url(), "Player");
  REQUIRE(g.RunUntil([&] { return g.Count<ap::event::BindProposed>() == 1; }));
  REQUIRE(g.client.AnswerBind(g.LastProposal().proposal_id, ap::BindDecision::kConfirm));
  CHECK_FALSE(g.client.Binding().Bound());
  CHECK(fs::exists(path));
  g.client.Say("after the stale binding attempt");
  REQUIRE(fake::WaitUntil([&] { return server.Count("Say") == 1; }));
  CHECK_EQ(ChecksSent(server, 1001), 0U);
  CHECK_EQ(ChecksSent(server, 1002), 0U);

  g.client.UnloadSave();
  g.client.LoadSave(save);
  CHECK(g.client.Collected(1001));
  CHECK(g.client.Collected(1002));
  REQUIRE(g.RunUntil([&] { return g.Count<ap::event::BindProposed>() == 2; }));
  REQUIRE(g.client.AnswerBind(g.LastProposal().proposal_id, ap::BindDecision::kConfirm));
  CHECK(g.client.Binding().Bound());
  g.client.Say("after retrying with both checks");
  REQUIRE(fake::WaitUntil([&] { return server.Count("Say") == 2; }));
  CHECK_EQ(ChecksSent(server, 1001), 1U);
  CHECK_EQ(ChecksSent(server, 1002), 1U);
}

TEST_CASE("fake_binding_rereads_an_unbound_log_with_unchanged_metadata") {
  TempDir const dir;
  fake::Server const server(RoomWith(0));
  Game g(Game::MakeConfig(dir.path));
  g.bind = Game::Bind::kIgnore;
  const auto save = ap::SaveBinding::Create();
  const auto path = dir.path / ap::CheckLog::UnboundFileName(save.save_id);
  const ap::LogOwner owner{.seed = {}, .slot = -1, .slot_name = {}, .save_id = save.save_id};
  g.client.LoadSave(save);
  REQUIRE(g.client.Check(1001) == ap::CheckResult::kSavedUnbound);
  bool reload = false;
  SUBCASE("reopen on reload") { reload = true; }
  SUBCASE("reread at confirmation") {}

  const auto size = fs::file_size(path);
  const auto modified = fs::last_write_time(path);
  const ap::LogEntry other{.kind = ap::LogEntry::Kind::kCheck,
                           .location = 1002,
                           .time = "2026-12-21T18:00:00Z",
                           .mod_version = "test-1"};
  std::ofstream(path, std::ios::binary)
      << ap::CheckLog::FormatHeader(owner) << ap::CheckLog::FormatEntry(other);
  REQUIRE(fs::file_size(path) == size);
  fs::last_write_time(path, modified);

  if (reload) {
    g.client.UnloadSave();
    g.client.LoadSave(save);
    CHECK(g.client.Collected(1001));
    CHECK(g.client.Collected(1002));
  }
  g.client.Connect(server.Url(), "Player");
  REQUIRE(g.RunUntil([&] { return g.Count<ap::event::BindProposed>() == 1; }));
  auto proposal = g.LastProposal().proposal_id;
  if (!reload) {
    REQUIRE(g.client.AnswerBind(proposal, ap::BindDecision::kConfirm));
    CHECK_FALSE(g.client.Binding().Bound());
    CHECK(g.client.Collected(1001));
    CHECK(g.client.Collected(1002));
    CHECK_FALSE(g.client.AnswerBind(proposal, ap::BindDecision::kConfirm));
    REQUIRE(g.RunUntil([&] { return g.Count<ap::event::BindProposed>() == 2; }));
    CHECK_EQ(g.LastProposal().unbound_checks, 2U);
    proposal = g.LastProposal().proposal_id;
  }
  REQUIRE(g.client.AnswerBind(proposal, ap::BindDecision::kConfirm));
  REQUIRE(g.RunUntil([&] { return g.Count<ap::event::SaveBound>() == 1; }));
  g.client.Say("after both checks merge");
  REQUIRE(fake::WaitUntil([&] { return server.Count("Say") == 1; }));
  CHECK_EQ(ChecksSent(server, 1001), 1U);
  CHECK_EQ(ChecksSent(server, 1002), 1U);
}

TEST_CASE("fake_binding_survives_an_exception_after_log_installation") {
  using Operation = ap::ClientTestAccess::Operation;
  TempDir const dir;
  fake::Server const server(RoomWith(0));
  Game g(Game::MakeConfig(dir.path), [](Operation op) {
    if (op == Operation::kAfterLogMerge) InjectFailure();
  });
  const auto save = ap::SaveBinding::Create();
  const auto path = dir.path / ap::CheckLog::UnboundFileName(save.save_id);
  g.client.LoadSave(save);
  REQUIRE(g.client.Check(1001) == ap::CheckResult::kSavedUnbound);
  g.bind = Game::Bind::kIgnore;
  g.client.Connect(server.Url(), "Player");
  REQUIRE(g.RunUntil([&] { return g.Count<ap::event::BindProposed>() == 1; }));
  REQUIRE(g.client.AnswerBind(g.LastProposal().proposal_id, ap::BindDecision::kConfirm));
  CHECK(g.client.Binding().Bound());
  CHECK_EQ(g.client.Binding().slot, kSelf);
  CHECK(fs::is_regular_file(path));
  g.client.Say("after the log installation fault");
  REQUIRE(fake::WaitUntil([&] { return server.Count("Say") == 1; }));
  CHECK_EQ(ChecksSent(server, 1001), 1U);
}

TEST_CASE("fake_binding_retains_live_items_after_followup_failure") {
  using Operation = ap::ClientTestAccess::Operation;
  TempDir const dir;
  fake::Server server(RoomWith(1));
  auto config = Game::MakeConfig(dir.path);
  bool automatic = false;
  SUBCASE("explicit answer") {}
  SUBCASE("automatic binding after the connection") { automatic = true; }
  config.confirm_bind = !automatic;

  Game g(std::move(config), [](Operation op) {
    if (op == Operation::kAfterBind) InjectFailure();
  });
  g.bind = Game::Bind::kIgnore;
  g.client.Connect(server.Url(), "Player");
  REQUIRE(g.RunUntil([&] { return g.Count<ap::event::Connected>() == 1; }));
  g.client.LoadSave(ap::SaveBinding::Create());
  if (!automatic) {
    REQUIRE(g.RunUntil([&] { return g.Count<ap::event::BindProposed>() == 1; }));
    REQUIRE(g.client.AnswerBind(g.LastProposal().proposal_id, ap::BindDecision::kConfirm));
  }
  REQUIRE(g.RunUntil([&] { return g.applied.size() == 1; }));

  server.Give({FromOther(2002, 101)});
  REQUIRE(g.RunUntil([&] { return g.applied.size() == 2; }));
  CHECK(g.NoDuplicates());
}

TEST_CASE("fake_automatic_binding_recovers_from_a_precommit_failure") {
  using Operation = ap::ClientTestAccess::Operation;
  TempDir const dir;
  fake::Server const server(RoomWith(1));
  auto config = Game::MakeConfig(dir.path);
  config.confirm_bind = false;
  bool fail_bind = true;
  Game g(std::move(config), [&](Operation op) {
    if (op == Operation::kBind && std::exchange(fail_bind, false)) {
      InjectFailure();
    }
    if (op == Operation::kAfterBind) InjectFailure();
  });

  SUBCASE("save before connection") {
    g.client.LoadSave(ap::SaveBinding::Create());
    g.client.Connect(server.Url(), "Player");
  }
  SUBCASE("connection before save") {
    g.client.Connect(server.Url(), "Player");
    REQUIRE(g.RunUntil([&] { return g.Count<ap::event::Connected>() == 1; }));
    g.client.LoadSave(ap::SaveBinding::Create());
  }
  REQUIRE(g.RunUntil([&] {
    return std::ranges::any_of(g.events, [](const ap::Event& event) {
      const auto* log = std::get_if<ap::event::Log>(&event);
      return log && log->level == ap::event::Log::Level::kError;
    });
  }));
  CHECK_FALSE(g.client.Binding().Bound());
  CHECK(g.client.Check(1001) == ap::CheckResult::kSavedUnbound);

  g.client.Connect(server.Url(), "Player");
  REQUIRE(
      g.RunUntil([&] { return g.Count<ap::event::SaveBound>() == 1 && g.applied.size() == 1; }));
  g.client.Say("after the binding replay");
  REQUIRE(fake::WaitUntil([&] { return server.Count("Say") == 1; }));
  CHECK_EQ(ChecksSent(server, 1001), 1U);
}

TEST_CASE("fake_bind_declined_stays_unbound_until_next_connect") {
  TempDir const dir;
  fake::Server server(RoomWith(3));
  Game g(dir.path);
  g.bind = Game::Bind::kDecline;
  g.client.LoadSave(ap::SaveBinding::Create());
  (void)g.client.Check(1001);
  g.client.Connect(server.Url(), "Player");

  CHECK(g.RunUntil([&] { return g.Count<ap::event::BindProposed>() == 1; }));
  g.RunFor(std::chrono::milliseconds(300));
  CHECK(!g.client.Binding().Bound());
  CHECK((g.client.PendingCount() == 0 && g.applied.empty()));
  CHECK_EQ(ChecksSent(server, 1001), 0);

  // A reconnect after a drop doesn't ask again in the same Connect()...
  server.Drop();
  CHECK(g.RunUntil([&] { return server.Count("Connect") == 2 && g.IsConnected(); }));
  g.RunFor(std::chrono::milliseconds(300));
  CHECK(g.Count<ap::event::BindProposed>() == 1);

  // ... a new Connect() does.
  g.bind = Game::Bind::kConfirm;
  g.client.Connect(server.Url(), "Player");
  CHECK(g.RunUntil([&] { return g.Count<ap::event::SaveBound>() == 1 && g.applied.size() == 3; }));
  CHECK(g.Count<ap::event::BindProposed>() == 2);
  CHECK(fake::WaitUntil([&] { return ChecksSent(server, 1001) >= 1; }));
  CHECK(g.NoDuplicates());
}

TEST_CASE("fake_binding_answer_cannot_cross_room_changes") {
  TempDir const dir;
  fake::Server const first(RoomWith(0));
  auto second_room = RoomWith(0);
  second_room.seed = "another-room";
  fake::Server second(std::move(second_room));

  Game g(dir.path);
  g.bind = Game::Bind::kIgnore;
  g.client.LoadSave(ap::SaveBinding::Create());
  CHECK(g.client.Check(1001) == ap::CheckResult::kSavedUnbound);
  g.client.Connect(first.Url(), "Player");
  REQUIRE(g.RunUntil([&] { return g.Count<ap::event::BindProposed>() == 1; }));
  const auto old_id = g.LastProposal().proposal_id;

  g.client.Connect(second.Url(), "Player");
  REQUIRE(g.RunUntil([&] { return g.Count<ap::event::BindProposed>() == 2; }));
  const auto& current = g.LastProposal();
  CHECK_EQ(current.seed, "another-room");
  CHECK_FALSE(g.client.AnswerBind(old_id, ap::BindDecision::kConfirm));
  CHECK_FALSE(g.client.AnswerBind(old_id, ap::BindDecision::kDecline));
  CHECK_FALSE(g.client.Binding().Bound());
  CHECK_EQ(second.Count("LocationChecks"), 0);

  REQUIRE(g.client.AnswerBind(current.proposal_id, ap::BindDecision::kConfirm));
  CHECK_EQ(g.client.Binding().seed, "another-room");
  CHECK_FALSE(g.client.AnswerBind(current.proposal_id, ap::BindDecision::kConfirm));
  g.client.Say("after binding answers");
  REQUIRE(fake::WaitUntil([&] { return second.Count("Say") == 1; }));
  CHECK_EQ(ChecksSent(second, 1001), 1);
  CHECK_EQ(first.Count("LocationChecks"), 0);
}

TEST_CASE("fake_binding_answer_expires_on_save_change_answer_or_disconnect") {
  TempDir const dir;
  fake::Server server(RoomWith(0));
  Game g(dir.path);
  g.bind = Game::Bind::kIgnore;
  g.client.LoadSave(ap::SaveBinding::Create());
  g.client.Connect(server.Url(), "Player");
  REQUIRE(g.RunUntil([&] { return g.Count<ap::event::BindProposed>() == 1; }));
  const auto before_load = g.LastProposal().proposal_id;

  const auto next_save = ap::SaveBinding::Create();
  g.client.LoadSave(next_save);
  CHECK(g.client.Check(1001) == ap::CheckResult::kSavedUnbound);
  REQUIRE(g.RunUntil([&] { return g.Count<ap::event::BindProposed>() == 2; }));
  const auto before_decline = g.LastProposal().proposal_id;
  CHECK_FALSE(g.client.AnswerBind(before_load, ap::BindDecision::kConfirm));
  REQUIRE(g.client.AnswerBind(before_decline, ap::BindDecision::kDecline));
  CHECK_FALSE(g.client.AnswerBind(before_decline, ap::BindDecision::kConfirm));
  CHECK_FALSE(g.client.Binding().Bound());

  server.Drop();
  REQUIRE(g.RunUntil([&] { return g.Count<ap::event::Connected>() == 2; }));
  CHECK_EQ(g.Count<ap::event::BindProposed>(), 2);

  g.client.Connect(server.Url(), "Player");
  REQUIRE(g.RunUntil([&] { return g.Count<ap::event::BindProposed>() == 3; }));
  const auto before_disconnect = g.LastProposal().proposal_id;
  g.client.Disconnect();
  CHECK_FALSE(g.client.AnswerBind(before_disconnect, ap::BindDecision::kConfirm));
  CHECK(g.RunUntil([&] { return g.client.State() == ap::ConnectionState::kDisconnected; }));
  CHECK_FALSE(g.client.AnswerBind(before_disconnect, ap::BindDecision::kDecline));
  CHECK_FALSE(g.client.Binding().Bound());
  CHECK(g.client.Collected(1001));
  CHECK(fs::exists(dir.path / ap::CheckLog::UnboundFileName(next_save.save_id)));
  CHECK_EQ(server.Count("LocationChecks"), 0);
}

TEST_CASE("fake_explicit_connect_retires_the_old_proposal_immediately") {
  TempDir const dir;
  fake::Server const server(RoomWith(0));
  Game g(dir.path);
  g.bind = Game::Bind::kIgnore;
  g.client.LoadSave(ap::SaveBinding::Create());
  g.client.Connect(server.Url(), "Player");
  REQUIRE(g.RunUntil([&] { return g.Count<ap::event::BindProposed>() == 1; }));
  const auto old_id = g.LastProposal().proposal_id;

  g.client.Connect(server.Url(), "Player");
  CHECK_FALSE(g.client.AnswerBind(old_id, ap::BindDecision::kDecline));
  REQUIRE(g.RunUntil([&] { return g.Count<ap::event::BindProposed>() == 2; }));
  const auto current = g.LastProposal();
  CHECK(current.proposal_id != old_id);
  CHECK(g.client.AnswerBind(current.proposal_id, ap::BindDecision::kConfirm));
}

TEST_CASE("fake_request_connect_reports_a_queue_failure_and_keeps_the_room") {
  using Operation = ap::ClientTestAccess::Operation;
  TempDir const dir;
  fake::Server const server(RoomWith(0));
  bool fail_connect = false;
  Game g(Game::MakeConfig(dir.path), [&](Operation op) {
    if (op == Operation::kConnect && fail_connect) InjectFailure();
  });
  g.bind = Game::Bind::kIgnore;
  g.client.LoadSave(ap::SaveBinding::Create());
  REQUIRE(g.client.RequestConnect(server.Url(), "Player"));
  REQUIRE(g.RunUntil([&] { return g.Count<ap::event::BindProposed>() == 1; }));
  REQUIRE(g.RunUntil([&] { return g.Count<ap::event::Connected>() == 1; }));
  const auto id = g.Last<ap::event::Connected>()->connection_id;
  CHECK(g.client.IsConnected(id));

  fail_connect = true;
  CHECK_FALSE(g.client.RequestConnect(server.Url(), "Player"));
  CHECK(g.client.IsConnected(id));
  g.RunFor(std::chrono::milliseconds(100));
  CHECK_FALSE(std::ranges::any_of(g.events, [](const ap::Event& event) {
    const auto* log = std::get_if<ap::event::Log>(&event);
    return log && log->level == ap::event::Log::Level::kError;
  }));
  CHECK_EQ(server.Count("Connect"), 1U);
  CHECK(g.client.AnswerBind(g.LastProposal().proposal_id, ap::BindDecision::kConfirm));
}

TEST_CASE("fake_disconnected_requires_a_finished_manual_disconnect") {
  using Operation = ap::ClientTestAccess::Operation;
  TempDir const dir;
  fake::Server server(RoomWith(0));
  bool fail = true;
  Game g(Game::MakeConfig(dir.path), [&](Operation op) {
    if (fail && (op == Operation::kConnect || op == Operation::kDisconnect)) InjectFailure();
  });
  CHECK(g.client.IsDisconnected());
  CHECK_FALSE(g.client.RequestConnect(server.Url(), "Player"));
  CHECK(g.client.IsDisconnected());

  fail = false;
  REQUIRE(g.client.RequestConnect(server.Url(), "Player"));
  CHECK_FALSE(g.client.IsDisconnected());
  REQUIRE(g.RunUntil([&] { return g.Count<ap::event::Connected>() == 1; }));
  CHECK_FALSE(g.client.IsDisconnected());

  // Losing the socket leaves the reconnect active even between attempts. A request that
  // cannot be queued must leave that reconnect alone.
  server.Stop();
  REQUIRE(fake::WaitUntil([&] { return g.client.State() == ap::ConnectionState::kDisconnected; }));
  CHECK_FALSE(g.client.IsDisconnected());
  fail = true;
  CHECK_FALSE(g.client.RequestConnect(server.Url(), "Player"));
  CHECK_FALSE(g.client.IsDisconnected());
  CHECK_FALSE(g.client.RequestDisconnect());
  CHECK_FALSE(g.client.IsDisconnected());

  fail = false;
  REQUIRE(g.client.RequestDisconnect());
  REQUIRE(fake::WaitUntil([&] { return g.client.IsDisconnected(); }));
  CHECK(g.client.State() == ap::ConnectionState::kDisconnected);
  REQUIRE(g.client.RequestConnect(server.Url(), "Player"));
  CHECK_FALSE(g.client.IsDisconnected());
}

TEST_CASE("fake_poll_pairs_a_handshake_proposal_with_its_connected_event") {
  TempDir const dir;
  fake::Server const server(RoomWith(0));
  Game g(dir.path);
  g.client.LoadSave(ap::SaveBinding::Create());
  REQUIRE(g.client.RequestConnect(server.Url(), "Player"));
  std::vector<ap::Event> batch;
  REQUIRE(fake::WaitUntil([&] {
    batch = g.client.Poll();
    return CountOf<ap::event::Connected>(batch) != 0 ||
           CountOf<ap::event::BindProposed>(batch) != 0;
  }));
  REQUIRE_EQ(CountOf<ap::event::BindProposed>(batch), 1U);
  REQUIRE_EQ(CountOf<ap::event::Connected>(batch), 1U);
  const auto it = std::ranges::find_if(
      batch, [](const ap::Event& e) { return std::holds_alternative<ap::event::BindProposed>(e); });
  REQUIRE(it != batch.end());
  const auto& proposal = std::get<ap::event::BindProposed>(*it);
  const auto next = std::next(it);
  REQUIRE(next != batch.end());
  const auto* connected = std::get_if<ap::event::Connected>(&*next);
  REQUIRE(connected != nullptr);
  CHECK_EQ(proposal.seed, connected->seed);
  CHECK_EQ(proposal.slot, connected->slot);
  CHECK_EQ(proposal.slot_name, connected->slot_name);
  CHECK(g.client.IsConnected(connected->connection_id));
  CHECK(g.client.IsProposalCurrent(proposal.proposal_id));

  // Loading another unbound save on this connection proposes without another handshake.
  g.client.LoadSave(ap::SaveBinding::Create());
  const auto loaded = g.client.Poll();
  CHECK_EQ(CountOf<ap::event::BindProposed>(loaded), 1U);
  CHECK_EQ(CountOf<ap::event::Connected>(loaded), 0U);
  CHECK(g.client.IsConnected(connected->connection_id));
  CHECK_FALSE(g.client.IsProposalCurrent(proposal.proposal_id));
}

TEST_CASE("fake_is_connected_names_only_the_latest_request") {
  TempDir const dir;
  fake::Server server(RoomWith(0));
  Game g(dir.path);
  CHECK_FALSE(g.client.IsConnected(0));
  REQUIRE(g.client.RequestConnect(server.Url(), "Player"));
  REQUIRE(g.RunUntil([&] { return g.Count<ap::event::Connected>() == 1; }));
  const auto first = g.Last<ap::event::Connected>()->connection_id;
  CHECK(g.client.IsConnected(first));

  // A newer request retires the old connection at once, before the I/O thread or a Poll.
  REQUIRE(g.client.RequestConnect(server.Url(), "Player"));
  CHECK_FALSE(g.client.IsConnected(first));
  REQUIRE(g.RunUntil([&] { return g.Count<ap::event::Connected>() == 2; }));
  const auto second = g.Last<ap::event::Connected>()->connection_id;
  CHECK(second != first);
  CHECK(g.client.IsConnected(second));
  CHECK_FALSE(g.client.IsConnected(first));

  // The library's own reconnect after a drop is a new connection, seen without a Poll.
  server.Drop();
  REQUIRE(fake::WaitUntil([&] {
    return server.Count("Connect") == 3 && g.client.State() == ap::ConnectionState::kConnected;
  }));
  CHECK_FALSE(g.client.IsConnected(second));
  REQUIRE(g.RunUntil([&] { return g.Count<ap::event::Connected>() == 3; }));
  const auto third = g.Last<ap::event::Connected>()->connection_id;
  CHECK(g.client.IsConnected(third));

  REQUIRE(g.client.RequestDisconnect());
  CHECK_FALSE(g.client.IsConnected(third));
}

TEST_CASE("fake_is_proposal_current_names_only_the_answerable_proposal") {
  TempDir const dir;
  fake::Server const server(RoomWith(0));
  bool fail_bind = false;
  Game g(Game::MakeConfig(dir.path), [&](ap::ClientTestAccess::Operation operation) {
    if (operation == ap::ClientTestAccess::Operation::kBind && std::exchange(fail_bind, false)) {
      InjectFailure();
    }
  });
  g.bind = Game::Bind::kIgnore;  // the test answers
  CHECK_FALSE(g.client.IsProposalCurrent(0));
  g.client.LoadSave(ap::SaveBinding::Create());
  REQUIRE(g.client.RequestConnect(server.Url(), "Player"));
  REQUIRE(g.RunUntil([&] { return g.Count<ap::event::BindProposed>() == 1; }));
  const auto first = g.LastProposal().proposal_id;
  CHECK(g.client.IsProposalCurrent(first));

  // Another save on the same connection retires it at once, before a Poll.
  const auto save = ap::SaveBinding::Create();
  g.client.LoadSave(save);
  CHECK_FALSE(g.client.IsProposalCurrent(first));
  REQUIRE(g.RunUntil([&] { return g.Count<ap::event::BindProposed>() == 2; }));
  const auto second = g.LastProposal().proposal_id;
  CHECK(g.client.IsProposalCurrent(second));

  // So does the identical binding loaded again, with or without an unload first.
  g.client.LoadSave(save);
  CHECK_FALSE(g.client.IsProposalCurrent(second));
  REQUIRE(g.RunUntil([&] { return g.Count<ap::event::BindProposed>() == 3; }));
  const auto third = g.LastProposal().proposal_id;
  CHECK(g.client.IsProposalCurrent(third));
  g.client.UnloadSave();
  CHECK_FALSE(g.client.IsProposalCurrent(third));
  g.client.LoadSave(save);
  REQUIRE(g.RunUntil([&] { return g.Count<ap::event::BindProposed>() == 4; }));
  const auto fourth = g.LastProposal().proposal_id;
  CHECK(g.client.IsProposalCurrent(fourth));

  // A current answer whose binding can't commit leaves the proposal current, still unbound.
  fail_bind = true;
  REQUIRE(g.client.AnswerBind(fourth, ap::BindDecision::kConfirm));
  CHECK_FALSE(fail_bind);
  CHECK_FALSE(g.client.Binding().Bound());
  CHECK(g.client.IsProposalCurrent(fourth));

  // A decline ends it; so does a new connection request.
  REQUIRE(g.client.AnswerBind(fourth, ap::BindDecision::kDecline));
  CHECK_FALSE(g.client.IsProposalCurrent(fourth));
  REQUIRE(g.client.RequestConnect(server.Url(), "Player"));
  REQUIRE(g.RunUntil([&] { return g.Count<ap::event::BindProposed>() == 5; }));
  const auto fifth = g.LastProposal().proposal_id;
  CHECK(g.client.IsProposalCurrent(fifth));
  REQUIRE(g.client.RequestConnect(server.Url(), "Player"));
  CHECK_FALSE(g.client.IsProposalCurrent(fifth));
  REQUIRE(g.RunUntil([&] { return g.Count<ap::event::BindProposed>() == 6; }));

  // A confirmation that commits ends it too.
  const auto sixth = g.LastProposal().proposal_id;
  REQUIRE(g.client.AnswerBind(sixth, ap::BindDecision::kConfirm));
  CHECK(g.client.Binding().Bound());
  CHECK_FALSE(g.client.IsProposalCurrent(sixth));
}

TEST_CASE("fake_connection_ids_are_unique_across_clients") {
  TempDir const dir;
  fake::Server const server(RoomWith(0));
  uint64_t old_id = 0;
  {
    Game old_game(dir.path);
    REQUIRE(old_game.client.RequestConnect(server.Url(), "Player"));
    REQUIRE(old_game.RunUntil([&] { return old_game.Count<ap::event::Connected>() == 1; }));
    old_id = old_game.Last<ap::event::Connected>()->connection_id;
  }
  Game g(dir.path);
  REQUIRE(g.client.RequestConnect(server.Url(), "Player"));
  REQUIRE(g.RunUntil([&] { return g.Count<ap::event::Connected>() == 1; }));
  CHECK(g.Last<ap::event::Connected>()->connection_id != old_id);
  CHECK_FALSE(g.client.IsConnected(old_id));
  CHECK(g.client.IsConnected(g.Last<ap::event::Connected>()->connection_id));
}

TEST_CASE("fake_save_loaded_during_connect_cannot_bind_the_retiring_room") {
  TempDir const dir;
  auto old_room = RoomWith(1);
  old_room.checked.insert(1001);
  fake::Server const first(std::move(old_room));
  auto next_room = RoomWith(1);
  next_room.seed = "next-room";
  next_room.checked.insert(1002);
  next_room.items.front().item = 200;
  fake::Server const second(std::move(next_room));
  Game g(dir.path);
  g.bind = Game::Bind::kIgnore;
  g.apply = false;
  g.client.Connect(first.Url(), "Player");
  REQUIRE(g.RunUntil([&] { return g.Count<ap::event::Connected>() == 1; }));

  g.client.Connect(second.Url(), "Player");
  g.client.LoadSave(ap::SaveBinding::Create());
  REQUIRE(g.RunUntil([&] { return g.Count<ap::event::Connected>() == 2; }));
  REQUIRE_EQ(g.Count<ap::event::BindProposed>(), 1);
  const auto proposal = g.LastProposal();
  CHECK_EQ(proposal.seed, "next-room");
  REQUIRE(g.client.AnswerBind(proposal.proposal_id, ap::BindDecision::kConfirm));
  REQUIRE(g.RunUntil([&] { return g.client.ReceivedItems().size() == 1; }));
  CHECK_EQ(g.client.ReceivedItems().front().item, 200);
  CHECK(g.client.Collected(1002));
  CHECK_FALSE(g.client.Collected(1001));

  g.client.Disconnect();
  g.client.LoadSave(ap::SaveBinding::Create());
  REQUIRE(g.RunUntil([&] { return g.Count<ap::event::Disconnected>() == 2; }));
  CHECK_EQ(g.Count<ap::event::BindProposed>(), 1);
  CHECK_FALSE(g.client.Binding().Bound());
}

TEST_CASE("fake_declined_room_cannot_inherit_another_rooms_proposal") {
  TempDir const dir;
  fake::Server server(RoomWith(0));
  Game g(dir.path);
  g.bind = Game::Bind::kIgnore;
  g.client.LoadSave(ap::SaveBinding::Create());
  (void)g.client.Check(1001);
  g.client.Connect(server.Url(), "Player");
  REQUIRE(g.RunUntil([&] { return g.Count<ap::event::BindProposed>() == 1; }));
  const auto first = g.LastProposal();
  REQUIRE(g.client.AnswerBind(first.proposal_id, ap::BindDecision::kDecline));

  server.WithRoom([](fake::Room& r) { r.seed = "another-room"; });
  server.Drop();
  REQUIRE(g.RunUntil([&] { return g.Count<ap::event::BindProposed>() == 2; }));
  const auto other_id = g.LastProposal().proposal_id;

  server.WithRoom([&](fake::Room& r) { r.seed = first.seed; });
  server.Drop();
  REQUIRE(g.RunUntil([&] { return g.Count<ap::event::Connected>() == 3; }));
  CHECK_EQ(g.Count<ap::event::BindProposed>(), 2);
  CHECK_FALSE(g.client.AnswerBind(other_id, ap::BindDecision::kConfirm));
  CHECK_FALSE(g.client.AnswerBind(other_id, ap::BindDecision::kDecline));
  CHECK_FALSE(g.client.Binding().Bound());
}

TEST_CASE("fake_progress_from_a_replaced_connection_is_dropped") {
  fake::Server const first(RoomWith(0));
  auto room = RoomWith(0);
  room.seed = "another-room";
  fake::Server const second(std::move(room));
  ap::SessionConfig cfg;
  cfg.game = "Test Game";
  std::binary_semaphore handshake_observed{0};
  std::binary_semaphore continue_io{0};
  std::atomic_bool io_resumed{false};
  uint64_t first_connection = 0;
  auto session = ap::SessionTestAccess::WithHooks(cfg, [&](ap::SessionEvent& event) {
    const auto* connected = std::get_if<ap::event::Connected>(&event);
    if (connected && first_connection == 0) {
      first_connection = connected->connection_id;
      handshake_observed.release();
      io_resumed = continue_io.try_acquire_for(std::chrono::seconds(10));
    }
    return true;
  });
  auto wait_connected = [&] {
    std::optional<ap::event::Connected> connected;
    REQUIRE(fake::WaitUntil([&] {
      for (auto& event : session.Poll()) {
        if (auto* value = std::get_if<ap::event::Connected>(&event);
            value && value->connection_id != first_connection) {
          connected = std::move(*value);
        }
      }
      return connected.has_value();
    }));
    return connected.value();
  };
  session.Connect(first.Url(), "Player");
  REQUIRE(handshake_observed.try_acquire_for(std::chrono::seconds(5)));
  // The hook holds dispatch after the first handshake. Progress is already queued when
  // Connect retires that handshake, but it has not reached the socket.
  CHECK(session.SendProgress(first_connection, {1001}, 30));
  session.LocationChecks({1003});
  session.StatusUpdate(10);
  session.Connect(second.Url(), "Player");
  continue_io.release();

  const auto new_room = wait_connected();
  REQUIRE(io_resumed.load());
  CHECK_EQ(new_room.seed, "another-room");

  // A caller can retain the old room's progress until its work reaches the session.
  // The following Say is a barrier on the same socket for both queued sends.
  CHECK(session.SendProgress(first_connection, {1001}, 30));
  REQUIRE(session.SendProgress(new_room.connection_id, {1002}, 20));
  session.LocationChecks({1004});
  session.StatusUpdate(30);
  session.Say("after progress sends");
  REQUIRE(fake::WaitUntil([&] { return second.Count("Say") == 1; }));
  auto checks = second.Commands("LocationChecks");
  REQUIRE_EQ(checks.size(), 2);
  CHECK_EQ(checks[0]["locations"], json::array({1002}));
  CHECK_EQ(checks[1]["locations"], json::array({1004}));
  auto statuses = second.Commands("StatusUpdate");
  REQUIRE_EQ(statuses.size(), 2);
  CHECK_EQ(statuses[0]["status"], 20);
  CHECK_EQ(statuses[1]["status"], 30);
  CHECK_EQ(first.Count("LocationChecks"), 0);
  CHECK_EQ(first.Count("StatusUpdate"), 0);
}

// Two sessions share IXWebSocket's process-wide network state (#36): one is torn down while the
// other disconnects, so both I/O threads release their sockets at once.
TEST_CASE("fake_two_sessions_tear_down_at_once") {
  fake::Server const server(RoomWith(0));
  ap::SessionConfig cfg;
  cfg.game = "Test Game";
  auto first = std::make_unique<ap::Session>(cfg);
  auto second = std::make_unique<ap::Session>(cfg);
  for (auto* session : {first.get(), second.get()}) {
    session->Connect(server.Url(), "Player");
    REQUIRE(fake::WaitUntil([&] {
      return std::ranges::any_of(session->Poll(), [](const ap::SessionEvent& event) {
        return std::holds_alternative<ap::event::Connected>(event);
      });
    }));
  }

  first->Disconnect();
  second.reset();
  first.reset();
  CHECK(fake::WaitUntil([&] { return server.OpenConnections() == 0; }));
}

TEST_CASE("fake_disconnect_event_failure_cannot_strand_a_connection_request") {
  fake::Server const server(RoomWith(0));
  TempDir const dir;
  std::atomic<bool> injected = false;
  Game g(Game::MakeConfig(dir.path), [&](ap::ClientTestAccess::Operation op) {
    if (op == ap::ClientTestAccess::Operation::kDisconnectEvent) {
      injected = true;
      InjectFailure();
    }
  });
  REQUIRE(g.client.RequestConnect(server.Url(), "Player"));
  REQUIRE(g.RunUntil([&] { return g.Count<ap::event::Connected>() == 1; }));

  SUBCASE("manual stop") {
    REQUIRE(g.client.RequestDisconnect());
    REQUIRE(fake::WaitUntil([&] { return injected && g.client.IsDisconnected(); }));
    CHECK_EQ(server.Count("Connect"), 1);
  }
  SUBCASE("replacement") {
    REQUIRE(g.client.RequestConnect(server.Url(), "Player"));
    REQUIRE(g.RunUntil([&] { return g.Count<ap::event::Connected>() == 2; }));
    CHECK(injected);
    CHECK_FALSE(g.client.IsDisconnected());
  }
}

TEST_CASE("fake_disconnect_event_failure_releases_the_old_slots_confirmations") {
  TempDir const dir;
  fake::Server server(RoomWith(0));
  const auto save = BoundSave(server, dir.path);
  server.SetHook([](fake::Conn&, const json& command) {
    return command.value("cmd", "") == "LocationScouts";
  });
  auto config = Game::MakeConfig(dir.path);
  config.cache_dir = dir.path / "fresh-cache";
  Game g(std::move(config), [](ap::ClientTestAccess::Operation op) {
    if (op == ap::ClientTestAccess::Operation::kDisconnectEvent) InjectFailure();
  });
  g.client.LoadSave(save);
  REQUIRE(g.client.Check(1002) == ap::CheckResult::kSavedOffline);
  REQUIRE(g.client.RequestConnect(server.Url(), "Player"));
  REQUIRE(g.RunUntil([&] { return g.client.PendingCheckCount() == 0; }));
  CHECK_EQ(g.Count<ap::event::CheckConfirmed>(), 0);

  SUBCASE("manual stop") {
    REQUIRE(g.client.RequestDisconnect());
    REQUIRE(g.RunUntil([&] { return g.client.IsDisconnected() && g.Logged("disconnect event"); }));
  }
  SUBCASE("replacement") {
    REQUIRE_EQ(g.Count<ap::event::Connected>(), 1);
    REQUIRE(g.client.RequestConnect(server.Url(), "Player"));
    REQUIRE(g.RunUntil([&] { return g.Count<ap::event::Connected>() == 2; }));
    // Both events describe the retiring slot and must precede the next handshake.
    int handshakes = 0;
    for (const auto& event : g.events) {
      if (std::holds_alternative<ap::event::Connected>(event)) ++handshakes;
      if (std::holds_alternative<ap::event::CheckConfirmed>(event) ||
          std::holds_alternative<ap::event::Disconnected>(event)) {
        CHECK_EQ(handshakes, 1);
      }
    }
  }
  CHECK_EQ(std::ranges::count_if(g.events,
                                 [](const ap::Event& event) {
                                   const auto* log = std::get_if<ap::event::Log>(&event);
                                   return log && log->level == ap::event::Log::Level::kError &&
                                          log->text == "could not queue the disconnect event";
                                 }),
           1);
  CHECK_EQ(g.Count<ap::event::Disconnected>(), 1);
  REQUIRE_EQ(g.Count<ap::event::CheckConfirmed>(), 1);
  const auto* confirmed = g.Last<ap::event::CheckConfirmed>();
  REQUIRE(confirmed);
  CHECK_EQ(confirmed->location, 1002);
  CHECK_FALSE(confirmed->contents);
}

TEST_CASE("fake_session_progress_wrappers_report_enqueue_failures") {
  fake::Server const server(RoomWith(0));
  ap::SessionConfig cfg;
  cfg.game = "Test Game";
  auto session = ap::SessionTestAccess::WithHooks(cfg, {}, InjectFailure);
  session.Connect(server.Url(), "Player");
  REQUIRE(fake::WaitUntil([&] {
    auto events = session.Poll();
    return std::ranges::any_of(events, [](const ap::SessionEvent& event) {
      return std::holds_alternative<ap::event::Connected>(event);
    });
  }));

  SUBCASE("location checks") { session.LocationChecks({1001}); }
  SUBCASE("status update") { session.StatusUpdate(30); }
  const auto events = session.Poll();
  CHECK_EQ(std::ranges::count_if(events,
                                 [](const ap::SessionEvent& event) {
                                   const auto* log = std::get_if<ap::event::Log>(&event);
                                   return log && log->level == ap::event::Log::Level::kError;
                                 }),
           1);
  session.Say("after the enqueue failure");
  REQUIRE(fake::WaitUntil([&] { return server.Count("Say") == 1; }));
  CHECK_EQ(server.Count("LocationChecks"), 0U);
  CHECK_EQ(server.Count("StatusUpdate"), 0U);
}

TEST_CASE("fake_bound_save_of_another_seed_is_refused") {
  TempDir const dir;
  fake::Server server(RoomWith(3));
  auto save = ap::SaveBinding::Create();
  save.seed = "99998888777766665555";
  save.slot = kSelf;
  save.slot_name = "Player";

  Game g(dir.path);
  g.client.LoadSave(save);
  g.client.Connect(server.Url(), "Player");
  CHECK(g.RunUntil([&] { return g.Count<ap::event::BindingProblem>() == 1; }));
  if (const auto* p = g.Last<ap::event::BindingProblem>()) {
    CHECK(p->kind == ap::event::BindingProblem::Kind::kSeedMismatch);
    CHECK(p->save_seed == save.seed);
    CHECK(p->server_seed == server.WithRoom([](fake::Room& r) { return r.seed; }));
  }

  CHECK(g.client.Check(1001) == ap::CheckResult::kSavedOffline);
  g.RunFor(std::chrono::milliseconds(500));
  CHECK_EQ(server.Count("Connect"), 0);  // not even Connect
  CHECK_EQ(server.Count("LocationChecks"), 0);
  CHECK((g.applied.empty() && g.client.PendingCount() == 0));
  CHECK(g.Count<ap::event::BindingProblem>() == 1);  // once
  CHECK(g.client.Binding().seed == save.seed);
}

TEST_CASE("fake_bound_save_of_another_slot_is_refused") {
  TempDir const dir;
  fake::Server server(RoomWith(3));
  auto seed = server.WithRoom([](fake::Room& r) { return r.seed; });
  auto save = ap::SaveBinding::Create();
  save.seed = seed;
  save.slot = 7;  // the server says "Player" is slot 1
  save.slot_name = "Player";

  Game g(dir.path);
  g.client.LoadSave(save);
  g.client.Connect(server.Url(), "Somebody");  // a bound save connects as its own slot
  CHECK(g.RunUntil([&] { return g.Count<ap::event::BindingProblem>() == 1; }));
  if (const auto* p = g.Last<ap::event::BindingProblem>()) {
    CHECK(p->kind == ap::event::BindingProblem::Kind::kSlotMismatch);
    CHECK((p->save_slot == 7 && p->server_slot == kSelf));
  }
  CHECK((!server.Commands("Connect").empty() &&
         server.Commands("Connect").front().value("name", "") == "Player"));

  (void)g.client.Check(1001);
  g.RunFor(std::chrono::milliseconds(500));
  CHECK_EQ(server.Count("LocationChecks"), 0);
  CHECK((g.applied.empty() && g.client.PendingCount() == 0));
  CHECK_EQ(g.client.Binding().slot, 7);
}

TEST_CASE("fake_refused_slot") {
  TempDir const dir;
  fake::Server const server(RoomWith(0));
  Game g(dir.path);
  g.client.LoadSave(ap::SaveBinding::Create());
  g.client.Connect(server.Url(), "Nobody");

  CHECK(g.RunUntil([&] { return g.Count<ap::event::Refused>() == 1; }));
  if (const auto* r = g.Last<ap::event::Refused>()) {
    CHECK(r->errors == std::vector<std::string>{"InvalidSlot"});
  }
  CHECK(g.client.State() == ap::ConnectionState::kRefused);
  CHECK(!g.client.Binding().Bound());
}

// ---------------------------------------------------------------- server rollback

TEST_CASE("fake_rollback_stops_items_and_clears_when_restored") {
  TempDir const dir;
  fake::Server server(RoomWith(5));
  auto save = BoundSave(server, dir.path);
  auto newer = server.WithRoom([](fake::Room& r) { return r.items; });
  server.WithRoom([](fake::Room& r) { r.items.resize(3); });  // restored from an older backup

  Game g(dir.path);
  g.client.LoadSave(save);
  g.client.Connect(server.Url(), "Player");

  CHECK(g.RunUntil([&] { return g.Count<ap::event::ServerRollback>() == 1; }));
  if (const auto* r = g.Last<ap::event::ServerRollback>()) {
    CHECK((r->save_items == 5 && r->server_items == 3));
    CHECK(r->resync_available);
  }
  CHECK(g.client.InServerRollback());

  // No items while it lasts, new ones neither; checks are still logged and sent.
  server.Give({FromOther(2100, 900)});
  CHECK(g.client.Check(1001) == ap::CheckResult::kSending);
  CHECK(fake::WaitUntil([&] { return ChecksSent(server, 1001) >= 1; }));
  g.RunFor(std::chrono::milliseconds(300));
  CHECK((g.applied.empty() && g.client.PendingCount() == 0));
  CHECK(g.client.ReceivedItems().empty());
  CHECK(g.Count<ap::event::ServerRollback>() == 1);  // once

  // The host restores the latest backup and the game reconnects: items flow again.
  server.WithRoom([&](fake::Room& r) {
    r.items = newer;
    r.items.push_back(FromOther(2101, 901));
    r.items.back().index = 5;
    r.checked.clear();
  });
  server.Drop();

  CHECK(g.RunUntil([&] { return g.Count<ap::event::ServerRollbackResolved>() == 1; }));
  if (const auto* r = g.Last<ap::event::ServerRollbackResolved>()) CHECK(!r->by_resync);
  CHECK(g.RunUntil([&] { return g.applied.size() == 1 && g.applied.contains(5); }));
  CHECK(!g.client.InServerRollback());
  CHECK_EQ(g.client.Binding().applied_count, 6);
  CHECK(fake::WaitUntil([&] { return ChecksSent(server, 1001) >= 2; }));  // resent
  CHECK(g.NoDuplicates());
}

TEST_CASE("fake_rollback_same_length_other_entries") {
  TempDir const dir;
  fake::Server server(RoomWith(5));
  auto save = BoundSave(server, dir.path);
  server.WithRoom([](fake::Room& r) { r.items[2].item = 4242; });  // re-hosted: another list

  Game g(dir.path);
  g.client.LoadSave(save);
  g.client.Connect(server.Url(), "Player");

  CHECK(g.RunUntil([&] { return g.Count<ap::event::ServerRollback>() == 1; }));
  if (const auto* r = g.Last<ap::event::ServerRollback>()) {
    CHECK((r->save_items == 5 && r->server_items == 5));
  }
  g.RunFor(std::chrono::milliseconds(200));
  CHECK(g.applied.empty());
}

TEST_CASE("fake_rollback_detected_mid_session") {
  TempDir const dir;
  fake::Server server(RoomWith(5));
  auto save = BoundSave(server, dir.path);

  Game g(dir.path);
  g.client.LoadSave(save);
  g.client.Connect(server.Url(), "Player");
  CHECK(g.RunUntil([&] { return g.IsConnected(); }));
  g.RunFor(std::chrono::milliseconds(200));
  CHECK(g.Count<ap::event::ServerRollback>() == 0);

  // The full list again (as a Sync answer), now shorter.
  server.WithRoom([](fake::Room& r) { r.items.resize(2); });
  server.Send(json::array({server.WithRoom([&](fake::Room&) { return server.ReceivedItems(0); })}));

  CHECK(g.RunUntil([&] { return g.Count<ap::event::ServerRollback>() == 1; }));
  CHECK(g.client.InServerRollback());
}

// A save that applied [S, A, B, C, D] (S a starting item); the server re-hosted without its save
// now has [S, C, A, E, S]: other order, B and D missing, E new, S twice.
struct ResyncSetup {
  TempDir dir;
  fake::Server server{RoomWith(0)};
  ap::SaveBinding save;
  std::vector<ap::Item> old_list, new_list;

  ResyncSetup() {
    ap::Item const s{.index = 0, .item = 77, .location = -2, .player = 0, .flags = 0};
    auto a = FromOther(2001, 101);
    auto b = FromOther(2002, 102);
    auto c = FromOther(2003, 103);
    auto d = FromOther(2004, 104);
    auto e = FromOther(2005, 105);

    old_list = {s, a, b, c, d};
    new_list = {s, c, a, e, s};
    for (size_t k = 0; k < old_list.size(); ++k) old_list[k].index = static_cast<int64_t>(k);
    for (size_t k = 0; k < new_list.size(); ++k) new_list[k].index = static_cast<int64_t>(k);

    server.WithRoom([&](fake::Room& r) { r.items = old_list; });
    save = BoundSave(server, dir.path);
    server.WithRoom([&](fake::Room& r) { r.items = new_list; });
  }
};

TEST_CASE("fake_resync_matches_by_identity") {
  ResyncSetup s;
  Game g(s.dir.path);
  g.client.LoadSave(s.save);
  g.client.Connect(s.server.Url(), "Player");

  CHECK(g.RunUntil([&] { return g.Count<ap::event::ResyncReady>() == 1; }));
  CHECK(g.Count<ap::event::ServerRollback>() == 1);
  if (const auto* r = g.Last<ap::event::ServerRollback>()) CHECK(r->resync_available);
  if (const auto* r = g.Last<ap::event::ResyncReady>()) CHECK(r->available);

  auto p = g.client.PreviewResync();
  CHECK(p.status == ap::ResyncPreview::Status::kAvailable);
  CHECK_EQ(p.matched.size(), 2);  // C and A, by (finding player, location), not by position
  CHECK((p.to_grant.size() == 1 && !p.to_grant.empty() && p.to_grant[0].location == 2005));
  CHECK_EQ(p.kept.size(), 2);  // B and D
  CHECK_EQ(p.unmatched.size(), 1);
  if (!p.unmatched.empty()) {
    CHECK((p.unmatched[0].item == 77 && p.unmatched[0].save == 1 && p.unmatched[0].server == 2));
  }
  CHECK(g.applied.empty());  // the preview changes nothing

  auto done = g.client.Resync();
  CHECK(done.status == ap::ResyncPreview::Status::kAvailable);
  CHECK(g.RunUntil([&] { return g.Count<ap::event::ServerRollbackResolved>() == 1; }));
  if (const auto* r = g.Last<ap::event::ServerRollbackResolved>()) CHECK(r->by_resync);
  CHECK(g.RunUntil([&] { return g.applied.size() == 1 && g.applied.contains(3); }));  // E
  CHECK((!g.modes.empty() && g.modes.back() == ap::ItemBatch::Mode::kRetry));

  auto b = g.client.Binding();
  CHECK_EQ(b.applied_count, 5);
  CHECK_EQ(b.pickups.size(), 2);  // B and D kept, applied silently when they come back

  // The other player's B comes back: applied silently, not given again.
  s.server.Give({FromOther(2002, 102)});
  CHECK(g.RunUntil([&] { return g.Count<ap::event::PickupsConfirmed>() == 1; }));
  if (const auto* c = g.Last<ap::event::PickupsConfirmed>()) {
    CHECK((c->items.size() == 1 && !c->items.empty() && c->items[0].location == 2002));
  }

  g.RunFor(std::chrono::milliseconds(200));
  CHECK_EQ(g.client.Binding().applied_count, 6);
  CHECK_EQ(g.client.Binding().pickups.size(), 1);
  CHECK_EQ(g.applied.size(), 1);
  CHECK(g.NoDuplicates());
}

TEST_CASE("fake_resync_unavailable_without_the_item_list_cache") {
  ResyncSetup const s;
  for (const auto& e : fs::directory_iterator(s.dir.path)) {
    if (e.path().filename().string().starts_with("items-")) fs::remove(e.path());
  }

  Game g(s.dir.path);
  g.client.LoadSave(s.save);
  g.client.Connect(s.server.Url(), "Player");

  CHECK(g.RunUntil([&] { return g.Count<ap::event::ResyncReady>() == 1; }));
  if (const auto* r = g.Last<ap::event::ServerRollback>()) CHECK(!r->resync_available);
  if (const auto* r = g.Last<ap::event::ResyncReady>()) CHECK(!r->available);
  CHECK(g.client.PreviewResync().status == ap::ResyncPreview::Status::kUnavailable);
  CHECK(g.client.Resync().status == ap::ResyncPreview::Status::kUnavailable);

  g.RunFor(std::chrono::milliseconds(200));
  CHECK(g.client.InServerRollback());
  CHECK_EQ(g.client.Binding().applied_count, 5);
  CHECK(g.applied.empty());
}

TEST_CASE("fake_resync_found_retry_preparation_failure_leaves_the_save_unchanged") {
  using Operation = ap::ClientTestAccess::Operation;
  ResyncSetup s;
  s.server.WithRoom([&](fake::Room& room) {
    room.items = {s.old_list[0], s.old_list[2], s.old_list[1]};
    for (size_t k = 0; k < room.items.size(); ++k) room.items[k].index = static_cast<int64_t>(k);
  });
  s.save.held_found = {{.item = {.index = -1, .item = 501, .location = 1002, .player = kSelf},
                        .kind = ap::HoldKind::kUnsupported,
                        .reason = "wait for safe point"}};
  Operation failure = Operation::kPrepareResyncFoundRetries;
  SUBCASE("retry allocation fails") {}
  SUBCASE("planning allocation fails") { failure = Operation::kPrepareResyncPlan; }
  bool fail_prepare = true;
  Game g(Game::MakeConfig(s.dir.path), [&](Operation op) {
    if (op != failure || !fail_prepare) return;
    fail_prepare = false;
    // std-exception: style -- Inject allocation failure while preparing the Found retries.
    throw std::bad_alloc{};
  });
  g.apply = false;
  g.client.LoadSave(s.save);
  g.client.Connect(s.server.Url(), "Player");
  REQUIRE(g.RunUntil([&] { return g.Count<ap::event::ResyncReady>() == 1; }));
  REQUIRE(g.client.InServerRollback());
  auto preview = g.client.PreviewResync();
  REQUIRE(preview.status == ap::ResyncPreview::Status::kAvailable);
  CHECK(preview.to_grant.empty());

  auto before = g.client.Binding().Encode();
  auto pending_before = g.client.PendingCount();
  ap::ResyncPreview unavailable;
  REQUIRE_NOTHROW(unavailable = g.client.Resync());
  CHECK_FALSE(fail_prepare);
  CHECK(unavailable.status == ap::ResyncPreview::Status::kUnavailable);
  CHECK(unavailable.matched.empty());
  CHECK(unavailable.to_grant.empty());
  CHECK(unavailable.kept.empty());
  CHECK(unavailable.unmatched.empty());
  CHECK(unavailable.warnings.empty());
  CHECK_EQ(g.client.Binding().Encode(), before);
  CHECK_EQ(g.client.PendingCount(), pending_before);
  CHECK(g.client.InServerRollback());
  CHECK(g.client.PendingItems(1).items.empty());
  g.Frame();
  CHECK_EQ(g.Count<ap::event::ServerRollbackResolved>(), 0);
  CHECK(g.Logged("retry Resync"));
  CHECK(g.client.PreviewResync().status == ap::ResyncPreview::Status::kAvailable);

  REQUIRE(g.client.Resync().status == ap::ResyncPreview::Status::kAvailable);
  CHECK_FALSE(g.client.InServerRollback());
  g.Frame();
  CHECK_EQ(g.Count<ap::event::ServerRollbackResolved>(), 1);
  auto held = g.client.HeldItems();
  REQUIRE_EQ(held.size(), 1);
  CHECK_EQ(held[0].item.index, -1);
  CHECK_EQ(held[0].kind, ap::HoldKind::kUnsupported);
  CHECK_EQ(held[0].reason, "wait for safe point");
  auto batch = g.client.PendingItems(1);
  REQUIRE(batch.mode == ap::ItemBatch::Mode::kFound);
  REQUIRE_EQ(batch.items.size(), 1);
  CHECK_EQ(batch.items[0].location, 1002);
  REQUIRE(g.client.MarkFound(1002));
  CHECK(g.client.PendingItems(1).items.empty());
}

TEST_CASE("fake_resync_keeps_publication_state_for_the_same_held_pickup_mismatch") {
  using Operation = ap::ClientTestAccess::Operation;
  TempDir const dir;
  auto room = RoomWith(1);
  room.items.push_back({.index = 1, .item = 777, .location = 1002, .player = kSelf});
  fake::Server server(std::move(room));
  auto save = BoundSave(server, dir.path);
  save.held = {{.index = 1, .kind = ap::HoldKind::kUnsupported, .reason = "held receipt"}};
  server.SetHook([](fake::Conn&, const json& command) {
    return command.value("cmd", "") == "LocationChecks" && HasLocation(command, 1002);
  });

  bool fail_warning = false;
  int64_t server_item = 777;
  SUBCASE("published mismatch moves to another index") {}
  SUBCASE("unpublished mismatch can still be logged") { fail_warning = true; }
  SUBCASE("changed item at the same index is a new mismatch") { server_item = 778; }

  const bool unpublished = fail_warning;
  Game g(Game::MakeConfig(dir.path), [&](Operation op) {
    if (op != Operation::kReportItemWarning || !fail_warning) return;
    fail_warning = false;
    // std-exception: style -- Leave the first mismatch pending when its log event cannot be queued.
    throw std::bad_alloc{};
  });
  g.apply = false;
  g.client.LoadSave(save);
  g.client.Connect(server.Url(), "Player");
  REQUIRE(g.RunUntil([&] {
    return g.Last<ap::event::Connected>() != nullptr && g.IsConnected() && g.client.Lookup(1002) &&
           g.client.ReceivedItems().size() == 2;
  }));
  REQUIRE(g.client.Check(1002, ap::OwnItem::kAlreadyGiven) == ap::CheckResult::kSending);
  auto warnings = [&] {
    return std::ranges::count_if(g.events, [](const ap::Event& event) {
      const auto* log = std::get_if<ap::event::Log>(&event);
      return log != nullptr && log->text.find("location 1002") != std::string::npos &&
             log->text.find("501") != std::string::npos;
    });
  };
  g.Frame();
  REQUIRE_EQ(warnings(), unpublished ? 0 : 1);

  server.WithRoom([server_item](fake::Room& r) {
    r.items[0].item = 909;
    r.items[1].item = server_item;
    if (server_item == 777) std::swap(r.items[0], r.items[1]);
    r.items[0].index = 0;
    r.items[1].index = 1;
  });
  server.Send(json::array({server.WithRoom([&](fake::Room&) { return server.ReceivedItems(0); })}));
  REQUIRE(g.RunUntil([&] { return g.Count<ap::event::ResyncReady>() == 1; }));
  auto preview = g.client.PreviewResync();
  REQUIRE(preview.status == ap::ResyncPreview::Status::kAvailable);
  CHECK(std::ranges::any_of(preview.warnings, [](const auto& warning) {
    return warning.find("location 1002") != std::string::npos;
  }));
  auto result = g.client.Resync();
  REQUIRE(result.status == ap::ResyncPreview::Status::kAvailable);
  CHECK(result.warnings == preview.warnings);

  auto require_held_retry = [&] {
    ap::ItemBatch batch;
    REQUIRE(g.RunUntil([&] {
      batch = g.client.PendingItems(2);
      return !batch.items.empty();
    }));

    REQUIRE(batch.mode == ap::ItemBatch::Mode::kRetry);
    REQUIRE_EQ(batch.items.size(), 2);
    size_t const held_index = server_item == 777 ? 0 : 1;
    const auto& offered = batch.items[held_index];
    REQUIRE_EQ(offered.index, static_cast<int64_t>(held_index));
    REQUIRE_EQ(offered.location, 1002);
    REQUIRE_EQ(offered.item, server_item);
    REQUIRE_EQ(offered.player, kSelf);
    const auto& unrelated = batch.items[1 - held_index];
    REQUIRE_EQ(unrelated.index, static_cast<int64_t>(1 - held_index));
    REQUIRE_EQ(unrelated.location, 2001);
    REQUIRE_EQ(unrelated.item, 909);
    REQUIRE_EQ(unrelated.player, kOther);

    auto held = g.client.HeldItems();
    REQUIRE(std::ranges::any_of(held, [&](const ap::HeldItem& entry) {
      return entry.item.index == offered.index && entry.item.location == offered.location &&
             entry.item.item == offered.item && entry.kind == ap::HoldKind::kUnsupported &&
             entry.reason == "held receipt";
    }));
  };
  require_held_retry();
  g.Frame();
  const auto expected = server_item == 777 ? 1 : 2;
  CHECK_EQ(warnings(), expected);
  CHECK(g.Logged("the server's item " + std::to_string(server_item) + " from location 1002"));
  auto current = g.client.Binding();
  g.client.LoadSave(current);
  require_held_retry();
  g.Frame();
  CHECK_EQ(warnings(), expected + 1);
}

TEST_CASE("fake_resync_unavailable_with_a_damaged_item_list_cache") {
  ResyncSetup const s;
  // Line 4 of 7 (entry 2) damaged: only entries 0 and 1 are readable, fewer than N = 5.
  auto path = s.dir.path / ap::ItemListCache::FileName(s.save.seed, s.save.slot);
  std::vector<std::string> lines;
  {
    std::ifstream in(path);
    for (std::string line; std::getline(in, line);) lines.push_back(line);
  }

  CHECK_EQ(lines.size(), 7);
  if (lines.size() > 4) lines[4] = "2 garbage";
  {
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    for (const auto& l : lines) out << l << "\n";
  }

  Game g(s.dir.path);
  g.client.LoadSave(s.save);
  g.client.Connect(s.server.Url(), "Player");
  CHECK(g.RunUntil([&] { return g.Count<ap::event::ResyncReady>() == 1; }));
  CHECK(g.client.PreviewResync().status == ap::ResyncPreview::Status::kUnavailable);
  CHECK(g.Logged("kept under an old name"));
}

TEST_CASE("fake_resync_waits_for_progress_to_queue") {
  using Operation = ap::ClientTestAccess::Operation;
  ResyncSetup const s;
  std::atomic_bool fail_progress{true};
  std::atomic_bool fail_preparation{false};
  Game g(Game::MakeConfig(s.dir.path), [&](Operation op) {
    if ((op == Operation::kSendProgress && fail_progress.load()) ||
        (op == Operation::kPrepareProgress && fail_preparation.load())) {
      InjectFailure();
    }
  });
  g.client.LoadSave(s.save);
  CHECK(g.client.Check(1001) == ap::CheckResult::kSavedOffline);
  auto progress_errors = [&] {
    return std::ranges::count_if(g.events, [](const ap::Event& event) {
      const auto* log = std::get_if<ap::event::Log>(&event);
      return log && log->level == ap::event::Log::Level::kError;
    });
  };

  g.client.Connect(s.server.Url(), "Player");
  REQUIRE(g.RunUntil([&] { return g.Count<ap::event::ServerRollback>() == 1; }));
  g.RunFor(std::chrono::milliseconds(300));
  CHECK_EQ(progress_errors(), 1);
  CHECK_EQ(g.Count<ap::event::ResyncReady>(), 0U);
  CHECK(g.client.PreviewResync().status == ap::ResyncPreview::Status::kNotReady);
  CHECK_EQ(ChecksSent(s.server, 1001), 0U);

  fail_progress = false;
  g.client.Connect(s.server.Url(), "Player");
  REQUIRE(g.RunUntil([&] { return g.Count<ap::event::ResyncReady>() == 1; }));
  CHECK_EQ(ChecksSent(s.server, 1001), 1U);

  fail_preparation = true;
  CHECK(g.client.Check(1002) == ap::CheckResult::kSavedOffline);
  g.Frame();
  CHECK_EQ(progress_errors(), 2);
  CHECK(g.client.PreviewResync().status == ap::ResyncPreview::Status::kNotReady);
  g.client.Say("after the incremental preparation failure");
  REQUIRE(fake::WaitUntil([&] { return s.server.Count("Say") == 1; }));
  CHECK_EQ(ChecksSent(s.server, 1002), 0U);

  fail_preparation = false;
  g.client.Connect(s.server.Url(), "Player");
  REQUIRE(g.RunUntil([&] { return g.Count<ap::event::ResyncReady>() == 2; }));
  CHECK_EQ(ChecksSent(s.server, 1002), 1U);
}

TEST_CASE("fake_retiring_the_connection_invalidates_ready_resync") {
  using Operation = ap::ClientTestAccess::Operation;
  ResyncSetup const s;
  std::atomic_bool pause{false};
  std::binary_semaphore paused{0};
  std::binary_semaphore resume{0};
  Game g(Game::MakeConfig(s.dir.path), [&](Operation op) {
    if (op != Operation::kAfterTick || !pause.exchange(false)) return;
    paused.release();
    (void)resume.try_acquire_for(std::chrono::seconds(10));
  });
  g.client.LoadSave(s.save);
  g.client.Connect(s.server.Url(), "Player");
  REQUIRE(g.RunUntil([&] { return g.Count<ap::event::ResyncReady>() == 1; }));
  REQUIRE(g.client.PreviewResync().status == ap::ResyncPreview::Status::kAvailable);

  pause = true;
  REQUIRE(paused.try_acquire_for(std::chrono::seconds(5)));
  g.client.Disconnect();
  CHECK(g.client.PreviewResync().status == ap::ResyncPreview::Status::kNotReady);
  CHECK(g.client.Resync().status == ap::ResyncPreview::Status::kNotReady);
  CHECK_EQ(g.client.Binding().applied_count, 5);
  resume.release();
}

TEST_CASE("fake_resync_probe_failure_stays_unavailable") {
  using Operation = ap::ClientTestAccess::Operation;
  ResyncSetup const s;
  std::optional<Operation> phase;
  SUBCASE("probe preparation") { phase = Operation::kPrepareProbe; }
  SUBCASE("probe enqueue") { phase = Operation::kQueueProbe; }
  SUBCASE("progress dispatch") { phase = Operation::kDispatchProgress; }
  REQUIRE(phase);
  std::atomic_bool fail_probe{true};
  Game g(Game::MakeConfig(s.dir.path), [&](Operation op) {
    if (op == *phase && fail_probe.load()) InjectFailure();
  });
  g.client.LoadSave(s.save);
  REQUIRE(g.client.Check(1001) == ap::CheckResult::kSavedOffline);
  const auto previous_syncs = s.server.Count("Sync");
  g.client.Connect(s.server.Url(), "Player");
  REQUIRE(g.RunUntil([&] {
    return std::ranges::any_of(g.events, [](const ap::Event& event) {
      const auto* log = std::get_if<ap::event::Log>(&event);
      return log && log->level == ap::event::Log::Level::kError;
    });
  }));
  g.client.Say("after the progress or probe failure");
  REQUIRE(fake::WaitUntil([&] { return s.server.Count("Say") == 1; }));
  CHECK_EQ(s.server.Count("Sync"), previous_syncs);
  CHECK(g.client.PreviewResync().status == ap::ResyncPreview::Status::kNotReady);

  fail_probe = false;
  g.client.Connect(s.server.Url(), "Player");
  REQUIRE(g.RunUntil([&] { return g.Count<ap::event::ResyncReady>() == 1; }));
}

TEST_CASE("fake_resync_waits_for_the_readiness_probe") {
  ResyncSetup s;
  struct Held {
    int conn;
    json command;
  };
  std::vector<Held> probes;
  s.server.SetHook([&](fake::Conn& c, const json& command) {
    if (command.value("cmd", "") != "Get" || !command.contains("gml_archipelago_probe")) {
      return false;
    }
    probes.push_back({.conn = c.Id(), .command = command});
    return true;  // not answered yet: the server is "still processing"
  });
  auto probe_count = [&] { return s.server.WithRoom([&](fake::Room&) { return probes.size(); }); };

  Game g(s.dir.path);
  g.client.LoadSave(s.save);
  g.client.Connect(s.server.Url(), "Player");
  REQUIRE(
      g.RunUntil([&] { return g.Count<ap::event::ServerRollback>() == 1 && probe_count() == 1; }));

  // Sync, then the probe, after the resent check log, on the same connection.
  {
    auto all = s.server.Commands();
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

  g.RunFor(std::chrono::milliseconds(300));
  CHECK(g.Count<ap::event::ResyncReady>() == 0);
  CHECK(g.client.PreviewResync().status == ap::ResyncPreview::Status::kNotReady);
  CHECK(g.client.Resync().status == ap::ResyncPreview::Status::kNotReady);
  CHECK((g.client.Binding().applied_count == 5 && g.client.InServerRollback()));

  // Retire the connection with the probe unanswered; the next connection probes again.
  SUBCASE("unexpected loss") { s.server.Drop(); }
  SUBCASE("explicit replacement") {
    g.client.Connect(s.server.Url(), "Player");
    CHECK(g.client.Resync().status == ap::ResyncPreview::Status::kNotReady);
  }
  REQUIRE(g.RunUntil([&] { return probe_count() == 2; }));

  // The first connection's probe, answered late on the new one: stale, ignored.
  auto answer = [&](size_t k) {
    s.server.WithRoom([&](fake::Room&) {
      json reply = probes[k].command;
      reply.erase("conn");
      reply["cmd"] = "Retrieved";
      reply["keys"] = {{"gml_archipelago_probe", nullptr}};
      s.server.Send(json::array({reply}));
    });
  };

  answer(0);
  g.RunFor(std::chrono::milliseconds(300));
  CHECK(g.Count<ap::event::ResyncReady>() == 0);
  CHECK(g.client.PreviewResync().status == ap::ResyncPreview::Status::kNotReady);

  answer(1);
  CHECK(g.RunUntil([&] { return g.Count<ap::event::ResyncReady>() == 1; }));
  if (const auto* r = g.Last<ap::event::ResyncReady>()) CHECK(r->available);
  CHECK(g.client.PreviewResync().status == ap::ResyncPreview::Status::kAvailable);
}

// ---------------------------------------------------------------- dropped connections

TEST_CASE("fake_drop_while_live_items_arrive") {
  TempDir const dir;
  fake::Server server(RoomWith(3));
  auto save = BoundSave(server, dir.path);

  Game g(dir.path);
  g.budget = 1;  // slow, so drops land in the middle of applying
  g.client.LoadSave(save);
  g.client.Connect(server.Url(), "Player");
  CHECK(g.RunUntil([&] { return g.IsConnected(); }));

  int64_t next = 0;
  for (int round = 0; round < 4; ++round) {
    for (int k = 0; k < 10; ++k, ++next) server.Give({FromOther(3000 + next, 700 + next)});
    server.Drop();  // right behind the last packet
    CHECK(g.RunUntil([&] { return g.IsConnected() && g.applied.size() >= 2; }));
  }

  CHECK(
      g.RunUntil([&] { return g.client.Binding().applied_count == 43; }, std::chrono::seconds(20)));
  g.RunFor(std::chrono::milliseconds(200));
  CHECK_EQ(g.applied.size(), 40);
  CHECK_EQ(g.client.PendingCount(), 0);
  CHECK(g.NoDuplicates());
  CHECK(g.Count<ap::event::ServerRollback>() == 0);
}

TEST_CASE("fake_held_found_survives_offline_reload_and_is_granted_once") {
  using Operation = ap::ClientTestAccess::Operation;
  TempDir const dir;
  fake::Server server(RoomWith(0));
  auto save = BoundSave(server, dir.path);
  server.SetHook([](fake::Conn&, const json& command) {
    return command.value("cmd", "") == "LocationChecks" && HasLocation(command, 1002);
  });

  std::optional<ap::SaveBinding> encoded;
  {
    Game online(dir.path);
    online.apply = false;
    online.client.LoadSave(save);
    online.client.Connect(server.Url(), "Player");
    REQUIRE(online.RunUntil([&] {
      return online.Last<ap::event::Connected>() != nullptr &&
             online.client.Lookup(1002).has_value();
    }));
    REQUIRE(online.client.Check(1002) == ap::CheckResult::kSending);
    ap::ItemBatch batch;
    REQUIRE(online.RunUntil([&] {
      batch = online.client.PendingItems(1);
      return !batch.items.empty();
    }));
    REQUIRE_EQ(batch.items.size(), 1);
    REQUIRE(batch.mode == ap::ItemBatch::Mode::kFound);
    REQUIRE(online.client.MarkFoundHeld(1002, ap::HoldKind::kTemporary, "unsafe: 100%"));
    CHECK_EQ(online.client.PendingCount(), 0);
    CHECK(online.client.PendingItems(1).items.empty());
    encoded = ap::SaveBinding::Decode(online.client.Binding().Encode());
    REQUIRE(encoded);
  }

  bool fail_grant_record = true;
  bool fail_confirmation = true;
  Game offline(Game::MakeConfig(dir.path), [&](Operation op) {
    if (op == Operation::kRecordFoundGrant && fail_grant_record) {
      fail_grant_record = false;
      // std-exception: style -- Inject an allocation failure at the Found grant evidence append.
      throw std::bad_alloc{};
    }
    if (op != Operation::kConfirmPickup || !fail_confirmation) return;
    fail_confirmation = false;
    // std-exception: style -- Inject an allocation failure at the receipt confirmation append.
    throw std::bad_alloc{};
  });
  offline.apply = false;
  offline.client.LoadSave(*encoded);
  auto held = offline.client.HeldItems();
  REQUIRE_EQ(held.size(), 1);
  CHECK_EQ(held[0].item.index, -1);
  CHECK_EQ(held[0].item.location, 1002);
  CHECK_EQ(held[0].kind, ap::HoldKind::kTemporary);
  CHECK_EQ(held[0].reason, "unsafe: 100%");
  auto batch = offline.client.PendingItems(1);
  REQUIRE_EQ(batch.items.size(), 1);
  CHECK(batch.mode == ap::ItemBatch::Mode::kFound);
  CHECK_EQ(batch.items[0].item, 501);
  ++offline.granted[{batch.items[0].player, batch.items[0].location}];
  auto before_report = offline.client.Binding().Encode();
  REQUIRE_FALSE(offline.client.MarkFound(1002));
  CHECK_FALSE(fail_grant_record);
  CHECK_EQ(offline.client.Binding().Encode(), before_report);
  batch = offline.client.PendingItems(1);
  REQUIRE_EQ(batch.items.size(), 1);
  CHECK(batch.mode == ap::ItemBatch::Mode::kFound);
  CHECK_EQ(batch.items[0].location, 1002);
  CHECK_EQ(batch.items[0].item, 501);

  REQUIRE(offline.client.MarkFound(1002));
  CHECK(offline.client.HeldItems().empty());

  offline.client.Connect(server.Url(), "Player");
  REQUIRE(offline.RunUntil([&] { return offline.IsConnected(); }));
  server.Give({{.item = 501, .location = 1002, .player = kSelf}});
  REQUIRE(offline.RunUntil([&] { return offline.client.ReceivedItems().size() == 1; }));
  auto before = offline.client.Binding();
  REQUIRE_EQ(before.pickups.size(), 1);
  REQUIRE_NOTHROW(batch = offline.client.PendingItems(1));
  CHECK_FALSE(fail_confirmation);
  CHECK(batch.items.empty());
  CHECK_EQ(offline.client.Binding().Encode(), before.Encode());
  CHECK_FALSE(offline.client.Received(0));
  offline.Frame();
  CHECK_EQ(offline.Count<ap::event::PickupsConfirmed>(), 0);

  offline.apply = true;
  REQUIRE(offline.RunUntil([&] { return offline.client.Received(0); }));
  offline.Frame();
  CHECK_EQ(offline.Count<ap::event::PickupsConfirmed>(), 1);
  const auto* confirmed = offline.Last<ap::event::PickupsConfirmed>();
  REQUIRE(confirmed);
  REQUIRE_EQ(confirmed->items.size(), 1);
  CHECK_EQ(confirmed->items[0].index, 0);
  CHECK_EQ(confirmed->items[0].item, 501);
  CHECK(offline.client.Received(0));
  CHECK(offline.client.Binding().pickups.empty());
  CHECK(offline.applied.empty());
  CHECK_EQ((offline.granted[{kSelf, 1002}]), 1);
  CHECK(offline.NoDuplicates());
}

TEST_CASE("fake_resync_omission_recovers_only_from_logged_checks_or_redelivery") {
  TempDir const dir;
  auto room = RoomWith(0);
  room.items.push_back({.item = 501, .location = 1002, .player = kSelf});
  fake::Server server(std::move(room));
  auto save = BoundSave(server, dir.path);
  save.held = {{.index = 0, .kind = ap::HoldKind::kTemporary, .reason = "old indexed hold"}};

  bool logged = true;
  bool grant_offline = false;
  SUBCASE("grant the logged pickup before its server receipt") { grant_offline = true; }
  SUBCASE("the receipt arrives before the logged pickup is granted") { grant_offline = false; }
  SUBCASE("no logged pickup can be granted speculatively") { logged = false; }
  if (logged) {
    ap::CheckLog log;
    ap::LogOwner const owner{
        .seed = save.seed, .slot = save.slot, .slot_name = save.slot_name, .save_id = {}};
    auto path = dir.path / ap::CheckLog::SlotFileName(save.seed, save.slot);
    auto result = log.Open(path, owner);
    REQUIRE((result == ap::CheckLog::OpenResult::kCreated ||
             result == ap::CheckLog::OpenResult::kOpened));
    REQUIRE(log.AppendCheck(1002, "2026-12-21T18:00:00Z", "test"));
  }

  server.WithRoom([](fake::Room& current) { current.items.clear(); });
  server.SetHook([](fake::Conn&, const json& command) {
    return command.value("cmd", "") == "LocationChecks" && HasLocation(command, 1002);
  });
  {
    Game online(dir.path);
    online.apply = false;
    online.client.LoadSave(save);
    online.client.Connect(server.Url(), "Player");
    REQUIRE(online.RunUntil([&] {
      return online.Count<ap::event::ResyncReady>() == 1 && online.client.Lookup(1002).has_value();
    }));
    auto plan = online.client.Resync();
    REQUIRE(plan.status == ap::ResyncPreview::Status::kAvailable);
    CHECK(plan.to_grant.empty());
    REQUIRE(online.client.PendingItems(1).items.empty());
    auto stored = ap::SaveBinding::Decode(online.client.Binding().Encode());
    REQUIRE(stored);
    CHECK(stored->held.empty());
    save = std::move(*stored);
  }

  Game reloaded(dir.path);
  reloaded.apply = grant_offline;
  reloaded.client.LoadSave(save);
  REQUIRE(reloaded.client.Lookup(1002));
  CHECK_EQ(reloaded.client.PendingCount(), logged ? 1 : 0);
  reloaded.Frame();
  CHECK_EQ((reloaded.granted[{kSelf, 1002}]), grant_offline ? 1 : 0);
  CHECK(reloaded.applied.empty());

  reloaded.apply = false;
  reloaded.client.Connect(server.Url(), "Player");
  REQUIRE(reloaded.RunUntil([&] { return reloaded.Last<ap::event::Connected>() != nullptr; }));
  server.Give({{.item = 501, .location = 1002, .player = kSelf}});
  REQUIRE(reloaded.RunUntil([&] { return reloaded.client.ReceivedItems().size() == 1; }));
  reloaded.apply = true;
  REQUIRE(reloaded.RunUntil([&] { return reloaded.client.Received(0); }));
  reloaded.Frame();
  CHECK_EQ((reloaded.granted[{kSelf, 1002}]), 1);
  CHECK_EQ(reloaded.applied.size(), grant_offline ? 0 : 1);
  CHECK_EQ(reloaded.Count<ap::event::PickupsConfirmed>(), grant_offline ? 1 : 0);
  CHECK(reloaded.NoDuplicates());
}

TEST_CASE("fake_already_given_after_cold_load_clears_only_its_indexed_found_hold") {
  using Operation = ap::ClientTestAccess::Operation;
  TempDir const dir;
  fake::Server server(RoomWith(0));
  auto save = BoundSave(server, dir.path);
  server.SetHook([](fake::Conn&, const json& command) {
    return command.value("cmd", "") == "LocationChecks" && HasLocation(command, 1002);
  });

  {
    Game online(dir.path);
    online.apply = false;
    online.client.LoadSave(save);
    online.client.Connect(server.Url(), "Player");
    REQUIRE(online.RunUntil([&] {
      return online.Last<ap::event::Connected>() != nullptr &&
             online.client.Lookup(1002).has_value();
    }));
    REQUIRE(online.client.Check(1002) == ap::CheckResult::kSending);
    ap::ItemBatch batch;
    REQUIRE(online.RunUntil([&] {
      batch = online.client.PendingItems(1);
      return !batch.items.empty();
    }));
    REQUIRE(batch.mode == ap::ItemBatch::Mode::kFound);
    REQUIRE(online.client.MarkFoundHeld(1002, ap::HoldKind::kTemporary, "unsafe"));

    server.Give({{.item = 501, .location = 1002, .player = kSelf}, FromOther(2001, 71)});
    REQUIRE(online.RunUntil([&] { return online.client.ReceivedItems().size() == 2; }));
    REQUIRE(online.RunUntil([&] {
      batch = online.client.PendingItems(2);
      return !batch.items.empty();
    }));
    REQUIRE_EQ(batch.items.size(), 1);
    REQUIRE_EQ(batch.items[0].index, 1);
    REQUIRE(online.client.MarkHeld(1, ap::HoldKind::kUnsupported, "unrelated"));
    auto saved = ap::SaveBinding::Decode(online.client.Binding().Encode());
    REQUIRE(saved);
    REQUIRE_EQ(saved->held.size(), 2);
    CHECK(saved->held_found.empty());
    save = std::move(*saved);
  }

  REQUIRE(fs::remove(dir.path / ap::ItemListCache::FileName(save.seed, save.slot)));
  {
    bool fail_record = true;
    Game offline(Game::MakeConfig(dir.path), [&](Operation op) {
      if (op != Operation::kRecordPickupEvidence || !fail_record) return;
      fail_record = false;
      // std-exception: style -- Inject allocation failure at the native grant evidence append.
      throw std::bad_alloc{};
    });
    offline.apply = false;
    offline.client.LoadSave(save);
    CHECK(offline.client.ReceivedItems().empty());
    REQUIRE(offline.client.Lookup(1002));
    REQUIRE(offline.client.Check(1002, ap::OwnItem::kAlreadyGiven) ==
            ap::CheckResult::kRetryGrantReport);
    CHECK_FALSE(fail_record);
    CHECK(offline.client.Collected(1002));
    CHECK_EQ(offline.client.Binding().Encode(), save.Encode());
    // Repeat only the report for the native grant before polling for items.
    REQUIRE(offline.client.Check(1002, ap::OwnItem::kAlreadyGiven) ==
            ap::CheckResult::kSavedOffline);
    auto saved = ap::SaveBinding::Decode(offline.client.Binding().Encode());
    REQUIRE(saved);
    REQUIRE_EQ(saved->pickups.size(), 1);
    CHECK_EQ(saved->pickups[0].location, 1002);
    save = std::move(*saved);
  }

  bool fail_publication = true;
  Game reopened(Game::MakeConfig(dir.path), [&](Operation op) {
    if (op != Operation::kPublishPickupConfirmation || !fail_publication) return;
    fail_publication = false;
    // std-exception: style -- Inject allocation failure at the public confirmation event append.
    throw std::bad_alloc{};
  });
  reopened.apply = false;
  ++reopened.granted[{kSelf, 1002}];  // the native grant reported twice above
  reopened.client.LoadSave(save);
  reopened.client.Connect(server.Url(), "Player");
  REQUIRE(reopened.RunUntil([&] { return reopened.IsConnected(); }));
  reopened.client.RetryHeld();
  ap::ItemBatch batch;
  REQUIRE(reopened.RunUntil([&] {
    batch = reopened.client.PendingItems(2);
    return !batch.items.empty();
  }));
  CHECK_FALSE(fail_publication);
  REQUIRE(batch.mode == ap::ItemBatch::Mode::kRetry);
  REQUIRE_EQ(batch.items.size(), 1);
  CHECK_EQ(batch.items[0].index, 1);
  CHECK(reopened.client.Received(0));
  REQUIRE(reopened.client.MarkApplied(1));
  CHECK(reopened.client.Binding().pickups.empty());
  reopened.Frame();
  CHECK_EQ(reopened.Count<ap::event::PickupsConfirmed>(), 0);
  CHECK(reopened.client.PendingItems(2).items.empty());
  reopened.Frame();
  CHECK_EQ(reopened.Count<ap::event::PickupsConfirmed>(), 1);
  const auto* confirmed = reopened.Last<ap::event::PickupsConfirmed>();
  REQUIRE(confirmed);
  REQUIRE_EQ(confirmed->items.size(), 1);
  CHECK_EQ(confirmed->items[0].index, 0);
  CHECK_EQ(confirmed->items[0].location, 1002);
  CHECK_EQ((reopened.granted[{kSelf, 1002}]), 1);

  auto saved = ap::SaveBinding::Decode(reopened.client.Binding().Encode());
  REQUIRE(saved);
  reopened.client.LoadSave(*saved);
  reopened.client.RetryHeld();
  CHECK(reopened.client.PendingItems(2).items.empty());
  reopened.Frame();
  CHECK_EQ(reopened.Count<ap::event::PickupsConfirmed>(), 1);
}

TEST_CASE("fake_early_pickup_confirmation_survives_event_publication_failure") {
  using Operation = ap::ClientTestAccess::Operation;
  TempDir const dir;
  fake::Server server(RoomWith(0));
  server.SetHook([](fake::Conn&, const json& command) {
    return command.value("cmd", "") == "LocationChecks" && HasLocation(command, 1002);
  });
  bool fail_publication = true;
  Game g(Game::MakeConfig(dir.path), [&](Operation op) {
    if (op != Operation::kPublishPickupConfirmation || !fail_publication) return;
    fail_publication = false;
    // std-exception: style -- Inject allocation failure at the public confirmation event append.
    throw std::bad_alloc{};
  });
  g.client.LoadSave(BoundSave(server, dir.path));
  g.client.Connect(server.Url(), "Player");
  REQUIRE(g.RunUntil([&] {
    return g.Last<ap::event::Connected>() != nullptr && g.IsConnected() && g.client.Lookup(1002);
  }));
  REQUIRE(g.client.Check(1002) == ap::CheckResult::kSending);
  REQUIRE(g.RunUntil([&] { return g.granted.contains({kSelf, 1002}); }));

  g.apply = false;
  server.Give({{.item = 501, .location = 1002, .player = kSelf}});
  REQUIRE(g.RunUntil([&] { return g.client.ReceivedItems().size() == 1; }));
  ap::ItemBatch batch;
  REQUIRE(g.RunUntil([&] {
    REQUIRE_NOTHROW(batch = g.client.PendingItems(1));
    REQUIRE(batch.items.empty());
    return !fail_publication;
  }));
  CHECK(g.client.Received(0));
  CHECK(g.client.Binding().pickups.empty());
  g.Frame();
  CHECK_EQ(g.Count<ap::event::PickupsConfirmed>(), 0);

  bool load_other_save = false;
  SUBCASE("publish the retained receipt once") {}
  SUBCASE("discard the receipt when another save replaces its binding") { load_other_save = true; }
  if (load_other_save) {
    ap::SaveBinding other = g.client.Binding();
    other.save_id = "other-save";
    g.client.LoadSave(other);
    server.Give({FromOther(2001, 71)});
    REQUIRE(g.RunUntil([&] {
      batch = g.client.PendingItems(1);
      return !batch.items.empty();
    }));
    REQUIRE_EQ(batch.items.size(), 1);
    CHECK_EQ(batch.items[0].index, 1);
    CHECK_EQ(batch.items[0].item, 71);
    CHECK_EQ(batch.items[0].location, 2001);
    CHECK_EQ(batch.items[0].player, kOther);
    CHECK_EQ(batch.remaining, 0);
  } else {
    REQUIRE(g.RunUntil([&] {
      REQUIRE(g.client.PendingItems(1).items.empty());
      return g.Count<ap::event::PickupsConfirmed>() != 0;
    }));
    const auto* confirmation = g.Last<ap::event::PickupsConfirmed>();
    REQUIRE(confirmation);
    REQUIRE_EQ(confirmation->items.size(), 1);
    CHECK_EQ(confirmation->items[0].index, 0);
    CHECK_EQ(confirmation->items[0].location, 1002);
  }
  g.Frame();
  CHECK_EQ(g.Count<ap::event::PickupsConfirmed>(), load_other_save ? 0 : 1);
  CHECK_EQ((g.granted[{kSelf, 1002}]), 1);
  CHECK(g.applied.empty());
}

TEST_CASE("fake_already_given_before_first_receipt_poll_preserves_the_found_hold") {
  TempDir const dir;
  fake::Server server(RoomWith(0));
  auto save = BoundSave(server, dir.path);
  server.SetHook([](fake::Conn&, const json& command) {
    return command.value("cmd", "") == "LocationChecks" && HasLocation(command, 1002);
  });

  Game g(dir.path);
  g.apply = false;
  g.client.LoadSave(save);
  g.client.Connect(server.Url(), "Player");
  REQUIRE(g.RunUntil([&] {
    return g.Last<ap::event::Connected>() != nullptr && g.client.Lookup(1002).has_value();
  }));
  REQUIRE(g.client.Check(1002) == ap::CheckResult::kSending);
  ap::ItemBatch batch;
  REQUIRE(g.RunUntil([&] {
    batch = g.client.PendingItems(1);
    return !batch.items.empty();
  }));
  REQUIRE(batch.mode == ap::ItemBatch::Mode::kFound);
  REQUIRE(g.client.MarkFoundHeld(1002, ap::HoldKind::kUnsupported, "held before receipt"));

  server.Give({{.item = 777, .location = 1002, .player = kSelf}});
  REQUIRE(g.RunUntil([&] { return g.client.ReceivedItems().size() == 1; }));
  REQUIRE(g.client.Check(1002, ap::OwnItem::kAlreadyGiven) == ap::CheckResult::kSending);
  REQUIRE(g.RunUntil([&] {
    CHECK(g.client.PendingItems(2).items.empty());
    return g.client.Binding().held.size() == 1;
  }));
  auto saved = ap::SaveBinding::Decode(g.client.Binding().Encode());
  REQUIRE(saved);
  REQUIRE_EQ(saved->pickups.size(), 1);
  CHECK_EQ(saved->pickups[0].item, 501);
  g.client.LoadSave(*saved);
  REQUIRE(g.RunUntil([&] {
    batch = g.client.PendingItems(2);
    return !batch.items.empty();
  }));
  REQUIRE(batch.mode == ap::ItemBatch::Mode::kRetry);
  REQUIRE_EQ(batch.items.size(), 1);
  CHECK_EQ(batch.items[0].item, 777);
  auto held = g.client.HeldItems();
  REQUIRE_EQ(held.size(), 1);
  CHECK_EQ(held[0].kind, ap::HoldKind::kUnsupported);
  CHECK_EQ(held[0].reason, "held before receipt");
  REQUIRE(g.client.MarkApplied(0));
  CHECK(g.client.PendingItems(2).items.empty());
}

TEST_CASE("fake_verified_already_given_mismatch_warns_and_keeps_the_server_retry") {
  TempDir const dir;
  auto room = RoomWith(0);
  room.items.push_back({.item = 777, .location = 1002, .player = kSelf});
  fake::Server server(std::move(room));
  auto save = BoundSave(server, dir.path);
  server.SetHook([](fake::Conn&, const json& command) {
    return command.value("cmd", "") == "LocationChecks" && HasLocation(command, 1002);
  });
  save.held = {{.index = 0, .kind = ap::HoldKind::kUnsupported, .reason = "previous Found hold"}};

  using Operation = ap::ClientTestAccess::Operation;
  bool fail_warning = false;
  bool change_save = false;
  SUBCASE("diagnostic sent") { fail_warning = false; }
  SUBCASE("diagnostic publication retries after a failed allocation") { fail_warning = true; }
  SUBCASE("a pending diagnostic does not survive changing saves") {
    fail_warning = true;
    change_save = true;
  }
  int failures = 0;
  Game g(Game::MakeConfig(dir.path), [&](Operation op) {
    if (op != Operation::kReportItemWarning || !fail_warning || failures != 0) return;
    ++failures;
    // std-exception: style -- Inject an allocation failure at the mismatch diagnostic enqueue.
    throw std::bad_alloc{};
  });
  g.apply = false;
  g.client.LoadSave(save);
  g.client.Connect(server.Url(), "Player");
  REQUIRE(g.RunUntil([&] {
    return g.Last<ap::event::Connected>() != nullptr && g.client.Lookup(1002).has_value() &&
           g.client.ReceivedItems().size() == 1;
  }));
  REQUIRE_EQ(g.client.Lookup(1002)->item, 501);
  REQUIRE_EQ(g.client.ReceivedItems()[0].item, 777);
  REQUIRE(g.client.Check(1002, ap::OwnItem::kAlreadyGiven) == ap::CheckResult::kSending);
  g.Frame();
  CHECK_EQ(g.Logged("the server's item 777 from location 1002"), !fail_warning);
  REQUIRE_EQ(g.client.Binding().pickups.size(), 1);
  CHECK_EQ(g.client.Binding().pickups[0].item, 501);
  auto held = g.client.HeldItems();
  REQUIRE_EQ(held.size(), 1);
  CHECK_EQ(held[0].kind, ap::HoldKind::kUnsupported);
  CHECK_EQ(held[0].reason, "previous Found hold");

  if (change_save) {
    save.save_id = "other-save";
    g.client.LoadSave(save);
    g.client.PendingItems(2);
    g.Frame();
    CHECK_EQ(failures, 1);
    CHECK_FALSE(g.Logged("the server's item 777 from location 1002"));
    return;
  }

  ap::ItemBatch batch;
  REQUIRE(g.RunUntil([&] {
    batch = g.client.PendingItems(2);
    return !batch.items.empty();
  }));
  REQUIRE(batch.mode == ap::ItemBatch::Mode::kRetry);
  REQUIRE_EQ(batch.items.size(), 1);
  CHECK_EQ(batch.items[0].item, 777);
  g.Frame();
  CHECK(g.Logged("the server's item 777 from location 1002"));
  REQUIRE(g.client.MarkHeld(0, ap::HoldKind::kUnsupported, "previous Found hold"));
  CHECK(g.client.PendingItems(2).items.empty());
  CHECK_EQ(g.client.Binding().pickups.size(), 1);
  g.client.RetryHeld();
  batch = g.client.PendingItems(2);
  REQUIRE(batch.mode == ap::ItemBatch::Mode::kRetry);
  REQUIRE_EQ(batch.items.size(), 1);
  CHECK_EQ(batch.items[0].item, 777);
  REQUIRE(g.client.MarkApplied(0));
  CHECK(g.client.Binding().pickups.empty());
  g.client.RetryHeld();
  CHECK(g.client.PendingItems(2).items.empty());
  g.Frame();
  CHECK_EQ(failures, fail_warning ? 1 : 0);
  CHECK_EQ(
      std::ranges::count_if(g.events,
                            [](const ap::Event& event) {
                              const auto* note = std::get_if<ap::event::Log>(&event);
                              return note != nullptr &&
                                     note->text.find("the server's item 777 from location 1002") !=
                                         std::string::npos;
                            }),
      1);
}

TEST_CASE("fake_unpublished_held_mismatch_warning_survives_applying_the_retry") {
  using Operation = ap::ClientTestAccess::Operation;
  TempDir const dir;
  auto room = RoomWith(0);
  room.items.push_back({.item = 777, .location = 1002, .player = kSelf});
  fake::Server server(std::move(room));
  auto save = BoundSave(server, dir.path);
  save.held = {{.index = 0, .kind = ap::HoldKind::kUnsupported, .reason = "held receipt"}};
  save.pickups = {{.player = kSelf, .location = 1002, .item = 501}};
  bool fail_warning = true;
  Game g(Game::MakeConfig(dir.path), [&](Operation op) {
    if (op != Operation::kReportItemWarning || !fail_warning) return;
    fail_warning = false;
    // std-exception: style -- Fail publication in the pull that offers the retry.
    throw std::bad_alloc{};
  });
  g.apply = false;
  g.client.LoadSave(save);
  g.client.Connect(server.Url(), "Player");
  REQUIRE(g.RunUntil([&] { return g.IsConnected() && g.client.ReceivedItems().size() == 1; }));
  g.apply = true;
  REQUIRE(g.RunUntil([&] { return g.client.Received(0); }));
  CHECK_FALSE(fail_warning);
  CHECK(g.client.HeldItems().empty());
  CHECK(g.client.Binding().pickups.empty());
  CHECK_EQ((g.granted[{kSelf, 1002}]), 1);
  CHECK_FALSE(g.Logged("the server's item 777 from location 1002"));

  bool change_save = false;
  SUBCASE("publish once after the retry was applied") {}
  SUBCASE("do not publish to a freshly loaded save") { change_save = true; }
  if (change_save) {
    auto current = g.client.Binding();
    current.save_id = "other-save";
    g.client.LoadSave(current);
  }

  g.Frame();
  g.Frame();
  g.Frame();
  CHECK_EQ(
      std::ranges::count_if(g.events,
                            [](const ap::Event& event) {
                              const auto* log = std::get_if<ap::event::Log>(&event);
                              return log != nullptr &&
                                     log->text.find("the server's item 777 from location 1002") !=
                                         std::string::npos;
                            }),
      change_save ? 0 : 1);
  CHECK_EQ((g.granted[{kSelf, 1002}]), 1);
  CHECK(g.NoDuplicates());
}

TEST_CASE("fake_native_grant_recording_failure_leaves_hold_and_allows_retry") {
  using Operation = ap::ClientTestAccess::Operation;
  TempDir const dir;
  auto room = RoomWith(0);
  room.items.push_back({.item = 777, .location = 1002, .player = kSelf});
  fake::Server server(std::move(room));
  auto save = BoundSave(server, dir.path);
  server.SetHook([](fake::Conn&, const json& command) {
    return command.value("cmd", "") == "LocationChecks" && HasLocation(command, 1002);
  });
  save.held = {{.index = 0, .kind = ap::HoldKind::kUnsupported, .reason = "held receipt"}};

  bool fail_record = true;
  Game g(Game::MakeConfig(dir.path), [&](Operation op) {
    if (op != Operation::kRecordPickupEvidence || !fail_record) return;
    fail_record = false;
    // std-exception: style -- Inject allocation failure before appending the grant evidence.
    throw std::bad_alloc{};
  });
  g.apply = false;
  g.client.LoadSave(save);
  g.client.Connect(server.Url(), "Player");
  REQUIRE(g.RunUntil([&] {
    return g.Last<ap::event::Connected>() != nullptr && g.client.Lookup(1002) &&
           g.client.ReceivedItems().size() == 1;
  }));

  REQUIRE(g.client.Check(1002, ap::OwnItem::kAlreadyGiven) == ap::CheckResult::kRetryGrantReport);
  CHECK_FALSE(fail_record);
  CHECK(g.client.Collected(1002));
  CHECK(g.client.Binding().pickups.empty());
  auto held = g.client.HeldItems();
  REQUIRE_EQ(held.size(), 1);
  CHECK_EQ(held[0].kind, ap::HoldKind::kUnsupported);
  CHECK_EQ(held[0].reason, "held receipt");
  g.Frame();
  CHECK(g.Logged("repeat Check with kAlreadyGiven"));
  g.client.Say("grant failure barrier");
  REQUIRE(g.RunUntil([&] { return server.Count("Say") == 1; }));
  CHECK_EQ(ChecksSent(server, 1002), 0);

  REQUIRE(g.client.Check(1002, ap::OwnItem::kAlreadyGiven) == ap::CheckResult::kSending);
  REQUIRE(g.RunUntil([&] { return ChecksSent(server, 1002) == 1; }));
  auto persisted = g.client.Binding();
  REQUIRE_EQ(persisted.pickups.size(), 1);
  CHECK_EQ(persisted.pickups[0].item, 501);
  auto batch = g.client.PendingItems(2);
  REQUIRE(batch.mode == ap::ItemBatch::Mode::kRetry);
  REQUIRE_EQ(batch.items.size(), 1);
  CHECK_EQ(batch.items[0].item, 777);
  REQUIRE(g.client.MarkApplied(0));
  CHECK(g.client.PendingItems(2).items.empty());
}

TEST_CASE("fake_failed_retry_request_leaves_mixed_holds_undue_until_retry_succeeds") {
  using Operation = ap::ClientTestAccess::Operation;
  TempDir const dir;
  fake::Server server(RoomWith(1));
  auto save = BoundSave(server, dir.path);
  save.held = {{.index = 0, .kind = ap::HoldKind::kTemporary, .reason = "indexed hold"}};
  save.held_found = {{.item = {.index = -1, .item = 501, .location = 1002, .player = kSelf},
                      .kind = ap::HoldKind::kTemporary,
                      .reason = "first found hold"},
                     {.item = {.index = -1, .item = 503, .location = 1004, .player = kSelf},
                      .kind = ap::HoldKind::kTemporary,
                      .reason = "second found hold"}};
  auto stored = ap::SaveBinding::Decode(save.Encode());
  REQUIRE(stored);

  int prepares_until_failure = 0;
  int injected_failures = 0;
  Game g(Game::MakeConfig(dir.path), [&](Operation op) {
    if (op != Operation::kPrepareFoundRetry || prepares_until_failure == 0) return;
    --prepares_until_failure;
    if (prepares_until_failure != 0) return;

    ++injected_failures;
    // std-exception: style -- Inject an allocation failure before staging the second Found item.
    throw std::bad_alloc{};
  });
  g.apply = false;
  g.client.LoadSave(*stored);
  g.client.Connect(server.Url(), "Player");
  REQUIRE(g.RunUntil([&] {
    return g.Last<ap::event::Connected>() != nullptr && g.client.ReceivedItems().size() == 1;
  }));

  ap::ItemBatch batch;
  REQUIRE(g.RunUntil([&] {
    batch = g.client.PendingItems(3);
    return !batch.items.empty();
  }));
  REQUIRE(batch.mode == ap::ItemBatch::Mode::kFound);
  REQUIRE_EQ(batch.items.size(), 2);
  REQUIRE(g.client.MarkFoundHeld(1002, ap::HoldKind::kTemporary, "first found hold"));
  REQUIRE(g.client.MarkFoundHeld(1004, ap::HoldKind::kTemporary, "second found hold"));
  REQUIRE(g.RunUntil([&] {
    batch = g.client.PendingItems(3);
    return !batch.items.empty();
  }));
  REQUIRE(batch.mode == ap::ItemBatch::Mode::kRetry);
  REQUIRE_EQ(batch.items.size(), 1);
  REQUIRE(g.client.MarkHeld(0, ap::HoldKind::kTemporary, "indexed hold"));
  CHECK_EQ(g.client.PendingCount(), 0);
  auto before = g.client.Binding().Encode();

  prepares_until_failure = 2;
  CHECK_NOTHROW(g.client.RetryHeld());
  CHECK_EQ(injected_failures, 1);
  CHECK_EQ(g.client.PendingCount(), 0);
  CHECK(g.client.PendingItems(3).items.empty());
  CHECK_EQ(g.client.Binding().Encode(), before);
  g.Frame();
  CHECK_EQ(g.client.HeldItems().size(), 3);
  CHECK(g.Logged("could not queue held Archipelago item retries"));

  g.client.RetryHeld();
  batch = g.client.PendingItems(3);
  REQUIRE(batch.mode == ap::ItemBatch::Mode::kFound);
  REQUIRE_EQ(batch.items.size(), 2);
  CHECK_EQ(batch.items[0].location, 1002);
  CHECK_EQ(batch.items[1].location, 1004);
  REQUIRE(g.client.MarkFound(1002));
  REQUIRE(g.client.MarkFound(1004));
  batch = g.client.PendingItems(3);
  REQUIRE(batch.mode == ap::ItemBatch::Mode::kRetry);
  REQUIRE_EQ(batch.items.size(), 1);
  CHECK_EQ(batch.items[0].index, 0);
  REQUIRE(g.client.MarkApplied(0));
  CHECK(g.client.PendingItems(3).items.empty());
}

TEST_CASE("fake_drop_between_location_checks_and_the_reply") {
  TempDir const dir;
  fake::Server server(RoomWith(0));
  auto save = BoundSave(server, dir.path);

  // The server processes the first LocationChecks for 1002 (our own item) and for 1001
  // (another player's), then the connection drops before it answers.
  std::atomic<bool> dropped{false};
  server.SetHook([&](fake::Conn& c, const json& command) {
    if (dropped || command.value("cmd", "") != "LocationChecks" || !HasLocation(command, 1002)) {
      return false;
    }
    dropped = true;
    fake::Conn muted;  // answers go nowhere
    server.Answer(muted, command);
    c.Close();
    return true;
  });

  Game g(dir.path);
  g.client.LoadSave(save);
  g.client.Connect(server.Url(), "Player");
  // The scout answer is in once Lookup() knows the location.
  CHECK(g.RunUntil([&] { return g.client.Lookup(1002).has_value(); }));

  (void)g.client.Check(1001);
  (void)g.client.Check(1002);  // own world: offered at once as Found
  g.client.Goal();

  CHECK(g.RunUntil([&] { return dropped && g.IsConnected() && server.Connections() == 3; }));
  CHECK(g.RunUntil([&] { return g.Count<ap::event::PickupsConfirmed>() == 1; }));
  CHECK(g.RunUntil([&] { return g.Count<ap::event::CheckConfirmed>() == 2; }));

  g.RunFor(std::chrono::milliseconds(500));
  CHECK((g.granted[{kSelf, 1002}] == 1));  // given once, at pickup
  CHECK(g.applied.empty());                // the server's entry for it was absorbed
  CHECK((g.client.Binding().applied_count == 1 && g.client.Binding().pickups.empty()));
  CHECK(g.Count<ap::event::CheckConfirmed>() == 2);  // once per location
  CHECK_GE(ChecksSent(server, 1002), 2);             // resent on the new connection

  int goals = 0;  // resent on the new connection
  for (const auto& c : server.Commands("StatusUpdate")) {
    goals += static_cast<int>(c.value("status", 0) == 30 && c.value("conn", 0) == 3);
  }
  CHECK_GE(goals, 1);
  CHECK_EQ(g.client.PendingCheckCount(), 0);
  CHECK(g.NoDuplicates());
}

TEST_CASE("fake_drop_before_the_server_processes_checks") {
  TempDir const dir;
  fake::Server server(RoomWith(0));
  auto save = BoundSave(server, dir.path);

  std::atomic<bool> dropped{false};
  server.SetHook([&](fake::Conn& c, const json& command) {
    if (dropped || command.value("cmd", "") != "LocationChecks" || !HasLocation(command, 1003)) {
      return false;
    }
    dropped = true;
    c.Close();  // never processed
    return true;
  });

  Game g(dir.path);
  g.client.LoadSave(save);
  g.client.Connect(server.Url(), "Player");
  CHECK(g.RunUntil([&] { return g.client.Lookup(1003).has_value(); }));

  (void)g.client.Check(1003);

  CHECK(g.RunUntil([&] { return g.Count<ap::event::CheckConfirmed>() == 1; }));
  CHECK(server.WithRoom([](fake::Room& r) { return r.checked.count(1003) == 1; }));
  CHECK_EQ(server.Connections(), 3);
  g.RunFor(std::chrono::milliseconds(200));
  CHECK(g.NoDuplicates());
}

// A Found item the game hasn't reported when the server's entry comes gives way to it.
TEST_CASE("fake_found_item_gives_way_to_the_server_entry") {
  TempDir const dir;
  fake::Server server(RoomWith(0));
  auto save = BoundSave(server, dir.path);

  Game g(dir.path);
  g.client.LoadSave(save);
  g.client.Connect(server.Url(), "Player");
  CHECK(g.RunUntil([&] { return g.client.Lookup(1004).has_value(); }));

  g.apply = false;  // the game is busy (a cutscene)
  (void)g.client.Check(1004);
  CHECK(fake::WaitUntil(
      [&] { return server.WithRoom([](fake::Room& r) { return r.items.size(); }) == 1; }));
  g.RunFor(std::chrono::milliseconds(300));

  g.apply = true;
  CHECK(g.RunUntil([&] { return g.client.Binding().applied_count == 1; }));
  g.RunFor(std::chrono::milliseconds(200));
  CHECK((g.granted[{kSelf, 1004}] == 1));
  CHECK_EQ(g.applied.size(), 1);  // as the server's entry, not as a find
  CHECK(g.NoDuplicates());
}

TEST_CASE("fake_drop_during_connect") {
  TempDir const dir;
  fake::Server server(RoomWith(3));
  std::atomic<int> drops{0};
  server.SetHook([&](fake::Conn& c, const json& command) {
    if (command.value("cmd", "") != "Connect" || drops >= 2) return false;
    ++drops;
    c.Close();  // no answer to Connect
    return true;
  });

  Game g(dir.path);
  g.client.LoadSave(ap::SaveBinding::Create());
  (void)g.client.Check(1001);
  g.client.Connect(server.Url(), "Player");

  CHECK(g.RunUntil([&] { return g.applied.size() == 3; }, std::chrono::seconds(20)));
  g.RunFor(std::chrono::milliseconds(100));
  CHECK_EQ(server.Connections(), 3);
  CHECK(g.Count<ap::event::BindProposed>() == 1);
  CHECK(g.Count<ap::event::SaveBound>() == 1);
  CHECK(fake::WaitUntil([&] { return ChecksSent(server, 1001) >= 1; }));
  CHECK(g.NoDuplicates());
}

TEST_CASE("fake_drop_while_a_bind_is_proposed") {
  TempDir const dir;
  fake::Server server(RoomWith(3));
  Game g(dir.path);
  g.bind = Game::Bind::kIgnore;
  auto save = ap::SaveBinding::Create();
  g.client.LoadSave(save);
  (void)g.client.Check(1001);
  g.client.Connect(server.Url(), "Player");

  REQUIRE(g.RunUntil([&] { return g.Count<ap::event::BindProposed>() == 1; }));
  const auto old_id = g.LastProposal().proposal_id;

  server.Stop();  // the player answers after the connection is gone
  REQUIRE(fake::WaitUntil([&] { return !g.IsConnected(); }));
  CHECK_FALSE(g.client.AnswerBind(old_id, ap::BindDecision::kConfirm));
  CHECK_FALSE(g.client.AnswerBind(old_id, ap::BindDecision::kDecline));
  g.client.ConfirmBind();
  g.client.DeclineBind();
  g.RunFor(std::chrono::milliseconds(200));
  CHECK(g.Count<ap::event::SaveBound>() == 0);
  CHECK(!g.client.Binding().Bound());

  server.Start();
  CHECK(g.RunUntil([&] { return g.Count<ap::event::BindProposed>() == 2; },
                   std::chrono::seconds(20)));  // asked again
  CHECK(g.client.AnswerBind(g.LastProposal().proposal_id, ap::BindDecision::kConfirm));
  CHECK(g.RunUntil([&] { return g.applied.size() == 3; }));
  CHECK(g.Count<ap::event::SaveBound>() == 1);
  if (const auto* b = g.Last<ap::event::SaveBound>()) CHECK_EQ(b->merged_checks, 1);

  auto b = g.client.Binding();
  auto merged = dir.path / ap::CheckLog::MergedFileName(save.save_id, b.seed, b.slot);
  CHECK((fs::exists(merged) && !fs::exists(merged.string() + ".2")));
  CHECK(fake::WaitUntil([&] { return ChecksSent(server, 1001) >= 1; }));
  CHECK(g.NoDuplicates());
}

// The session's sends race the socket closing under them: a send queued while the connection
// is going away must not take the I/O thread down.
TEST_CASE("fake_sends_while_the_connection_drops") {
  fake::Room room = RoomWith(0);
  AddLocations(room, 400);
  fake::Server server(room);
  ap::SessionConfig cfg;
  cfg.game = "Test Game";
  ap::Session session(cfg);
  session.Connect(server.Url(), "Player");

  for (int round = 0; round < 4; ++round) {
    CHECK(fake::WaitUntil([&] { return session.State() == ap::ConnectionState::kConnected; }));
    auto said = server.Count("Say");
    std::atomic<bool> stop{false};
    std::thread spam([&] {
      for (int64_t k = 0; !stop; ++k) {
        // NOLINTNEXTLINE(bugprone-unsafe-functions) -- the pacing under test: bursts
        if (k % 64 == 0) std::this_thread::sleep_for(std::chrono::microseconds(100));
        session.LocationChecks({1001 + (k % 400)});
        session.Say("hello");
        session.Get({"key"});
      }
    });

    CHECK(fake::WaitUntil([&] { return server.Count("Say") > said + 64; }));
    server.Drop();
    CHECK(fake::WaitUntil([&] { return session.State() != ap::ConnectionState::kConnected; }));
    stop = true;
    spam.join();
    session.Poll();
  }

  CHECK(fake::WaitUntil([&] { return session.State() == ap::ConnectionState::kConnected; }));
  CHECK_EQ(server.Connections(), 5);  // each round's drop met by a new connection
  session.LocationChecks({1001});
  CHECK(fake::WaitUntil(
      [&] { return server.WithRoom([](fake::Room& r) { return r.checked.count(1001) == 1; }); }));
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
size_t PeakMemoryKib() {
  PROCESS_MEMORY_COUNTERS pmc{};
  GetProcessMemoryInfo(GetCurrentProcess(), &pmc, sizeof pmc);
  return pmc.PeakWorkingSetSize / 1024;
}
#else
size_t PeakMemoryKib() {
  rusage u{};
  getrusage(RUSAGE_SELF, &u);
#ifdef __APPLE__
  return static_cast<size_t>(u.ru_maxrss) / 1024;
#else
  return static_cast<size_t>(u.ru_maxrss);
#endif
}
#endif

double MsSince(std::chrono::steady_clock::time_point t) {
  return std::chrono::duration<double>(std::chrono::steady_clock::now() - t).count() * 1000;
}

TEST_CASE("fake_large_backlog") {
  constexpr size_t kItems = 10000;
  TempDir const dir;
  fake::Room room = RoomWith(0);
  for (size_t k = 0; k < kItems; ++k) {
    // mostly other players' finds, every tenth a starting item (special location)
    room.items.push_back(
        ((k % 10) != 0U)
            ? FromOther(static_cast<int64_t>(10000 + k), static_cast<int64_t>(100 + (k % 50)))
            : ap::Item{.index = 0, .item = 77, .location = -2, .player = 0, .flags = 0});
    room.items.back().index = static_cast<int64_t>(k);
  }

  fake::Server server(room);
  auto memory_before = PeakMemoryKib();

  // A new save joins: the whole list is catch-up, applied 64 per frame without sleeping.
  Game g(dir.path);
  g.client.LoadSave(ap::SaveBinding::Create());
  auto t0 = std::chrono::steady_clock::now();
  g.apply = false;
  g.client.Connect(server.Url(), "Player");
  CHECK(fake::WaitUntil([&] {
    g.Frame();
    return g.client.PendingCount() == kItems;
  }));

  double const to_offered = MsSince(t0);
  g.apply = true;
  auto t1 = std::chrono::steady_clock::now();
  size_t frames = 0;
  while (g.applied.size() < kItems && MsSince(t1) < 30000) {
    g.Frame();
    ++frames;
  }

  double const to_apply = MsSince(t1);
  CHECK(g.applied.size() == kItems);
  CHECK(std::cmp_equal(g.client.Binding().applied_count, kItems));
  CHECK(g.NoDuplicates());
  CHECK(std::ranges::all_of(g.modes, [](auto m) { return m == ap::ItemBatch::Mode::kCatchUp; }));
  auto save = g.client.Binding();
  auto encoded = save.Encode().size();

  // Reconnecting with all of it applied: the list is checked against the fingerprint again.
  auto t2 = std::chrono::steady_clock::now();
  server.Drop();
  CHECK(g.RunUntil([&] { return server.Connections() == 2 && g.IsConnected(); }));
  g.RunFor(std::chrono::milliseconds(100));
  double const reconnect = MsSince(t2);
  CHECK((g.client.PendingCount() == 0 && g.Count<ap::event::ServerRollback>() == 0));

  // Then 2,000 live items, one packet each, as fast as the server can send them.
  constexpr size_t kLive = 2000;
  auto t3 = std::chrono::steady_clock::now();
  for (size_t k = 0; k < kLive; ++k) {
    server.Give({FromOther(static_cast<int64_t>(50000 + k), 300)});
  }
  CHECK(g.RunUntil([&] { return g.applied.size() == kItems + kLive; }, std::chrono::seconds(60)));
  double const live = MsSince(t3);
  CHECK(g.NoDuplicates());

  // A reloaded save with the whole list: the load and the check on connect.
  auto t4 = std::chrono::steady_clock::now();
  {
    Game again(dir.path);
    again.client.LoadSave(g.client.Binding());
    again.client.Connect(server.Url(), "Player");
    CHECK(again.RunUntil([&] { return again.IsConnected(); }));
    again.RunFor(std::chrono::milliseconds(50));
    CHECK((again.client.PendingCount() == 0 && again.applied.empty()));
  }
  double const reload = MsSince(t4);
  auto memory_after = PeakMemoryKib();

  std::printf(
      "  backlog of %zu: offered %.0f ms after connect(), applied in %.0f ms (%zu frames of 64, "
      "%.1f us/frame); reconnect %.0f ms; %zu live packets %.0f ms; reload and connect %.0f ms; "
      "binding %zu bytes; peak memory %zu -> %zu KiB\n",
      kItems, to_offered, to_apply, frames,
      (frames != 0U) ? to_apply * 1000 / static_cast<double>(frames) : 0.0, reconnect, kLive, live,
      reload, encoded, memory_before, memory_after);

  CHECK_LT(to_offered, 5000);
  CHECK_LT(to_apply, 5000);
  CHECK_LT(live, 30000);
  if (!kAddressSanitizer) CHECK(memory_after - memory_before < size_t{256} * 1024);
}

// ---------------------------------------------------------------- malformed packets

TEST_CASE("fake_malformed_and_unexpected_packets") {
  TempDir const dir;
  fake::Server server(RoomWith(3));
  auto save = BoundSave(server, dir.path);
  Game g(dir.path);
  g.client.LoadSave(save);
  g.client.Connect(server.Url(), "Player");
  CHECK(g.RunUntil([&] { return g.IsConnected(); }));
  g.RunFor(std::chrono::milliseconds(200));

  // Reported: apclientpp reports it ("onmessage() error") and drops the rest of the packet.
  // Dropped: the session drops the message before apclientpp reads it, which it can't do safely.
  enum class Outcome : uint8_t { kRead, kReported, kDropped };
  struct Case {
    std::string text;
    Outcome outcome;
  };
  std::vector<Case> const cases = {
      {.text = "this is not json", .outcome = Outcome::kReported},
      {.text = R"({"cmd":"PrintJSON"})",
       .outcome = Outcome::kReported},  // an object, not a list of commands
      {.text = "[]", .outcome = Outcome::kRead},
      {.text = "[1, 2, 3]", .outcome = Outcome::kReported},
      {.text = R"([{"cmd":"NoSuchCommand","x":1}])", .outcome = Outcome::kRead},
      {.text = R"([{"nocmd":1}])", .outcome = Outcome::kReported},
      {.text = R"([{"cmd":42}])", .outcome = Outcome::kReported},
      {.text = R"([{"cmd":"ReceivedItems"}])", .outcome = Outcome::kReported},
      {.text = R"([{"cmd":"ReceivedItems","index":"3","items":[]}])",
       .outcome = Outcome::kReported},
      {.text =
           R"([{"cmd":"ReceivedItems","index":3,"items":[{"item":"x","location":1,"player":2}]}])",
       .outcome = Outcome::kReported},
      {.text = R"([{"cmd":"ReceivedItems","index":3,"items":[{"location":1,"player":2}]}])",
       .outcome = Outcome::kDropped},
      {.text = R"([{"cmd":"ReceivedItems","index":3,"items":{"a":{"item":1,"player":2}}}])",
       .outcome = Outcome::kDropped},
      {.text = R"([{"cmd":"ReceivedItems","index":3,"items":{"a":1}}])",
       .outcome = Outcome::kReported},
      {.text = R"([{"cmd":"ReceivedItems","index":3,"items":[]}])", .outcome = Outcome::kRead},
      {.text =
           R"([{"cmd":"ReceivedItems","index":-5,"items":[{"item":1,"location":1,"player":2}]}])",
       .outcome = Outcome::kRead},
      {.text = R"([{"cmd":"LocationInfo","locations":5}])", .outcome = Outcome::kReported},
      {.text = R"([{"cmd":"LocationInfo"}])", .outcome = Outcome::kRead},
      {.text = R"([{"cmd":"LocationInfo","locations":[{"item":1,"location":1}]}])",
       .outcome = Outcome::kDropped},
      {.text = R"([{"cmd":"RoomUpdate","checked_locations":"x"}])", .outcome = Outcome::kReported},
      {.text = R"([{"cmd":"RoomUpdate","checked_locations":[1001.5]}])", .outcome = Outcome::kRead},
      {.text = R"([{"cmd":"PrintJSON","data":"x"}])", .outcome = Outcome::kReported},
      {.text = R"([{"cmd":"PrintJSON","data":[{"type":"item_id","text":5}]}])",
       .outcome = Outcome::kReported},
      {.text = R"([{"cmd":"PrintJSON"}])", .outcome = Outcome::kRead},
      {.text = R"([{"cmd":"Retrieved","keys":5}])",
       .outcome = Outcome::kRead},  // passed on, as a key ""
      {.text = R"([{"cmd":"Retrieved"}])", .outcome = Outcome::kRead},
      {.text = R"([{"cmd":"SetReply"}])", .outcome = Outcome::kRead},
      {.text = R"([{"cmd":"Bounced","data":1,"games":"x"}])", .outcome = Outcome::kReported},
      {.text = R"([{"cmd":"DataPackage","data":{"games":{"Test Game":{"item_name_to_id":5}}}}])",
       .outcome = Outcome::kDropped},
      {.text = R"([{"cmd":"InvalidPacket","type":"cmd","text":"x"}])", .outcome = Outcome::kRead},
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

    server.SendText(c.text);
    // a valid packet behind it, to know it was handled
    server.Send(json::array({{{"cmd", "PrintJSON"},
                              {"type", "Chat"},
                              {"message", c.text},
                              {"data", json::array({{{"text", "marker"}}})}}}));

    bool const seen = g.RunUntil(
        [&] {
          for (const auto& e : g.events) {
            if (const auto* p = std::get_if<ap::event::PrintJSON>(&e); p && p->message == c.text) {
              return true;
            }
          }
          return false;
        },
        std::chrono::seconds(5));

    bool const reported = logs_with("onmessage() error") > errors;
    bool const dropped = logs_with("dropped a server message apclientpp can't read safely") > drops;
    bool const as_expected = reported == (c.outcome == Outcome::kReported) &&
                             dropped == (c.outcome == Outcome::kDropped);
    if (!seen || !as_expected) {
      std::printf("  case %s: %s, %s, %s\n", c.text.c_str(), seen ? "handled" : "NOT handled",
                  reported ? "reported" : "not reported", dropped ? "dropped" : "not dropped");
    }
    CHECK(seen);
    CHECK(as_expected);
  }
  // Still the same session, still in step: a new item arrives and is applied once.
  CHECK((server.Connections() == 2 && g.IsConnected()));
  CHECK((g.client.Binding().applied_count == 3 && g.client.PendingCount() == 0));

  server.Give({FromOther(2100, 900)});
  CHECK(g.RunUntil([&] { return g.client.Binding().applied_count == 4; }));
  CHECK(g.Count<ap::event::ServerRollback>() == 0);
  CHECK(g.NoDuplicates());
}

// A cached data package is used while its checksum matches; one without its name tables (which
// apclientpp can't read safely) is fetched again instead.
TEST_CASE("fake_cached_data_package_without_names_is_fetched_again") {
  TempDir const dir;
  fake::Server server(RoomWith(3));
  auto save = BoundSave(server, dir.path);
  auto config = Game::MakeConfig(dir.path);
  config.cache_dir = dir.path / "cache";
  auto fetches = [&] {
    auto requests = server.Commands("GetDataPackage");
    return std::ranges::count_if(requests, [](const json& c) {
      return std::ranges::count(c.value("games", std::vector<std::string>{}), "Test Game") > 0;
    });
  };
  // Whether a new client fetched the package when it connected. A check confirmed right after
  // connecting is raised only once the scout answer and the packages it needs are in (SPEC.md,
  // "Checks belong to the slot, not to a save", 4). The session writes a fetched package to
  // cache_dir before it reports it (session.cc, Store::save), which is what releases them: so by
  // the CheckConfirmed any fetch has been made and the file is on disk. Each call checks a new
  // location (one of the other player's), so each raises one.
  auto fetched_on_connect = [&](int64_t location) {
    auto before = fetches();
    Game g(config);
    g.client.LoadSave(save);
    CHECK(g.client.Check(location) != ap::CheckResult::kNoSave);
    g.client.Connect(server.Url(), "Player");
    CHECK(g.RunUntil([&] { return g.Count<ap::event::CheckConfirmed>() == 1; }));
    return fetches() > before;
  };

  REQUIRE(fetched_on_connect(1001));
  fs::path package;
  for (const auto& entry : fs::directory_iterator(config.cache_dir)) {
    if (entry.path().filename().string().starts_with("datapackage-Test")) package = entry.path();
  }
  REQUIRE(!package.empty());

  CHECK(!fetched_on_connect(1003));

  auto j = json::parse(std::ifstream(package));
  j.erase("location_name_to_id");
  std::ofstream(package) << j.dump();
  CHECK(fetched_on_connect(1005));
}

TEST_CASE("fake_out_of_order_item_indexes") {
  TempDir const dir;
  fake::Server server(RoomWith(3));
  auto save = BoundSave(server, dir.path);

  Game g(dir.path);
  g.client.LoadSave(save);
  g.client.Connect(server.Url(), "Player");
  CHECK(g.RunUntil([&] { return g.IsConnected(); }));
  g.RunFor(std::chrono::milliseconds(200));
  auto syncs = server.Count("Sync");

  // A gap: entries 3 and 4 are on the server, but only entry 4 is sent. The client asks for
  // the whole list (Sync) instead of guessing.
  server.WithRoom([](fake::Room& r) {
    for (int k = 0; k < 2; ++k) {
      r.items.push_back(FromOther(2200 + k, 800 + k));
      r.items.back().index = static_cast<int64_t>(r.items.size() - 1);
    }
  });
  server.Send(json::array({server.WithRoom([&](fake::Room&) { return server.ReceivedItems(4); })}));
  CHECK(g.RunUntil([&] { return g.client.Binding().applied_count == 5; }));
  CHECK(server.Count("Sync") == syncs + 1);

  // An overlap: entries 3..5 again, with one new one: only the new one counts.
  server.WithRoom([](fake::Room& r) {
    r.items.push_back(FromOther(2300, 850));
    r.items.back().index = static_cast<int64_t>(r.items.size() - 1);
  });
  server.Send(json::array({server.WithRoom([&](fake::Room&) { return server.ReceivedItems(3); })}));
  CHECK(g.RunUntil([&] { return g.client.Binding().applied_count == 6; }));
  g.RunFor(std::chrono::milliseconds(200));
  CHECK_EQ(g.client.Binding().applied_count, 6);

  // The same packet twice: nothing new.
  auto again = server.WithRoom([&](fake::Room&) { return server.ReceivedItems(5); });
  server.Send(json::array({again}));
  server.Send(json::array({again}));
  g.RunFor(std::chrono::milliseconds(300));

  CHECK_EQ(g.client.Binding().applied_count, 6);
  CHECK_EQ(g.applied.size(), 3);
  CHECK(g.Count<ap::event::ServerRollback>() == 0);
  CHECK(g.NoDuplicates());
}

TEST_CASE("fake_room_info_again_mid_session") {
  TempDir const dir;
  fake::Server server(RoomWith(3));
  auto save = BoundSave(server, dir.path);

  Game g(dir.path);
  g.client.LoadSave(save);
  g.client.Connect(server.Url(), "Player");
  CHECK(g.RunUntil([&] { return g.IsConnected(); }));

  server.Send(json::array({server.WithRoom([&](fake::Room&) { return server.RoomInfo(); })}));
  CHECK(fake::WaitUntil([&] { return server.Count("Connect") == 2; }));

  server.Give({FromOther(2100, 900)});
  CHECK(g.RunUntil([&] { return g.client.Binding().applied_count == 4; }));
  g.RunFor(std::chrono::milliseconds(200));
  CHECK(g.NoDuplicates());
  CHECK(g.Count<ap::event::ServerRollback>() == 0);
}

// A Connected that apclientpp can't read leaves the connection unusable, not the client broken:
// the slot doesn't count as connected, nothing is sent for it, and the next connection works.
TEST_CASE("fake_broken_connected_packet") {
  TempDir const dir;
  fake::Server server(RoomWith(3));
  auto save = BoundSave(server, dir.path);
  std::atomic<bool> broken{true};
  server.SetHook([&](fake::Conn& c, const json& command) {
    if (!broken || command.value("cmd", "") != "Connect") return false;
    c.Send(json::array({{{"cmd", "Connected"}, {"team", 0}, {"slot", 1}}}));  // no players, ...
    return true;
  });

  Game g(dir.path);
  g.client.LoadSave(save);
  g.client.Connect(server.Url(), "Player");
  CHECK(g.RunUntil([&] { return g.Logged("onmessage() error"); }));
  g.RunFor(std::chrono::milliseconds(300));
  CHECK((!g.IsConnected() && g.Count<ap::event::Connected>() == 0));
  CHECK(g.client.Check(1001) == ap::CheckResult::kSavedOffline);

  broken = false;
  server.Drop();
  CHECK(g.RunUntil([&] { return g.IsConnected(); }));
  CHECK(fake::WaitUntil([&] { return ChecksSent(server, 1001) >= 1; }));
}

// MultiServer sends Connected and the item list in one message, and the library takes the list
// that comes with Connected as complete. A server that sends the list later makes a bound save's
// rollback show until a full list arrives (the re-sync probe's Sync asks for one at once), with
// no items meanwhile; then everything is as before.
TEST_CASE("fake_connected_and_items_in_separate_messages") {
  TempDir const dir;
  fake::Server server(RoomWith(5));
  auto save = BoundSave(server, dir.path);
  server.Give({FromOther(2100, 900), FromOther(2101, 901)});

  server.SetHook([&](fake::Conn& c, const json& command) {
    if (command.value("cmd", "") != "Connect") return false;
    auto list = server.WithRoom([](fake::Room& r) { return std::exchange(r.items, {}); });
    server.Answer(c, command);  // Connected alone: the room's list is empty for a moment
    server.WithRoom([&](fake::Room& r) { r.items = list; });
    return true;
  });

  Game g(dir.path);
  g.client.LoadSave(save);
  g.client.Connect(server.Url(), "Player");
  CHECK(g.RunUntil([&] { return g.Count<ap::event::ServerRollback>() == 1; }));
  server.Send(json::array({server.WithRoom([&](fake::Room&) { return server.ReceivedItems(0); })}));
  CHECK(g.RunUntil([&] { return g.Count<ap::event::ServerRollbackResolved>() == 1; }));
  CHECK(g.RunUntil([&] { return g.client.Binding().applied_count == 7; }));

  g.RunFor(std::chrono::milliseconds(200));
  CHECK((g.applied.size() == 2 && g.applied.contains(5) && g.applied.contains(6)));
  CHECK(g.Count<ap::event::ServerRollback>() == 1);
  CHECK(g.NoDuplicates());
}

}  // namespace
