// The client: a Session (session.cpp) plus the save binding, check log, item tracker and
// caches, with Archipelago's correctness rules wired between them. See SPEC.md.
//
// Locking: `m` guards everything. The session's hooks run on its I/O thread and take `m`; the
// game-facing functions take it on the game thread. Under `m` we may call the session (it only
// queues commands or reads its own state), never the other way round.
#include "gml/archipelago/client.hpp"

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <system_error>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

#include <nlohmann/json.hpp>
#include <nlohmann/json_fwd.hpp>

#include "gml/archipelago/check_log.hpp"
#include "gml/archipelago/item_list_cache.hpp"
#include "gml/archipelago/items.hpp"
#include "gml/archipelago/location_cache.hpp"
#include "gml/archipelago/session.hpp"
#include "text.hpp"

namespace gml::archipelago {
namespace {

using json = nlohmann::json;
using Level = event::Log::Level;
constexpr int kGoal = 30;  // ClientStatus.CLIENT_GOAL
constexpr const char* kProbe = "gml_archipelago_probe";
constexpr const char* kHintsMarker = "gml_archipelago_hints";

}  // namespace

struct Client::Impl {
  explicit Impl(Config c) : cfg(std::move(c)) {
    if (cfg.cache_dir.empty()) cfg.cache_dir = cfg.check_log_dir;

    SessionConfig sc;
    sc.game = cfg.game;
    sc.uuid = cfg.uuid;
    sc.client_version = cfg.client_version;
    sc.items_handling = 0b111;  // every item from the server: identity, replay and rollback need it
    sc.ca_file = cfg.ca_file;
    sc.data_package_dir = cfg.cache_dir;

    Session::Hooks hooks;
    hooks.event = [this](SessionEvent& e) { return on_event(e); };
    hooks.slot = [this](const std::string& seed) { return slot_for(seed); };
    hooks.tick = [this] { tick(); };

    std::scoped_lock const lock(m);  // the hooks wait for `session`
    session.reset(new Session(std::move(sc), std::move(hooks)));
  }

  Config cfg;
  mutable std::mutex m;
  std::vector<Event> events;
  std::string slot_name;  // from connect(), for an unbound save

  enum class Save { None, Unbound, Proposed, Bound } save = Save::None;
  ItemTracker tracker;  // the loaded save's binding, and the session's item list
  CheckLog log;         // the loaded save's: its slot's log, or its own while unbound
  LocationCache locations;
  std::string locations_seed;
  int locations_slot = -1;
  ItemLedger session_items;   // the connected slot's list; the tracker's copy only if it is the
                              // save's slot (else the save's cached list)
  ItemListCache items_cache;  // the session's list on disk (append-only)
  std::pair<uint64_t, size_t> items_cached{~0ULL, 0};  // the list items_cache was updated with

  // The current (or last) slot session, and what it learned.
  bool slot_connected = false;
  bool frame_dirty = false;  // re-check items once the session has handled the whole frame
  std::string session_seed;
  int session_team = 0;
  int session_slot = -1;
  std::string session_slot_name;
  std::set<int64_t> slot_locations;  // missing ∪ checked, from Connected
  std::set<int64_t> server_checked;
  bool scout_pending = false;
  std::set<std::pair<std::string, int>> declined;  // binds the player declined this run
  bool mismatch_reported = false;
  bool rollback_reported = false;  // event::ServerRollback emitted, not resolved yet
  // Check log entries a failed write left in memory are retried this often.
  std::chrono::steady_clock::time_point next_log_retry;
  // Re-sync readiness. Every resend of the log starts a new round; during a rollback the tick
  // then sends Sync and a Get probe. MultiServer handles a client's packets in order and answers
  // Sync with the whole list as it is after the resent LocationChecks, sent before the probe's
  // Retrieved: so once the probe comes back, the list holds every resent check's item.
  uint64_t resend_round = 0;
  uint64_t probed_round = 0;  // the round the last probe was sent for (0: none)
  bool resync_ready = false;
  // Names: from a connection until the scout's answer and the data packages it needs are in,
  // confirmations wait, so their contents carry names.
  bool names_pending = false;
  std::set<std::string> packages_requested;
  std::vector<int64_t> deferred_confirms;
  // Hints this slot's locations have on the server (finding player = this slot).
  bool hints_known = false;
  std::set<int64_t> server_hints, hints_wanted, hints_requested;

  std::unique_ptr<Session> session;  // last: destroyed (and its thread joined) first

  // ---------------------------------------------------------------- helpers (under m)

  void emit(Event e) { events.push_back(std::move(e)); }
  void log_event(Level level, std::string text) {
    emit(event::Log{.level = level, .text = std::move(text)});
  }
  void forward_log_warnings() {
    for (auto& w : log.take_warnings()) log_event(Level::Warning, std::move(w));
  }
  const SaveBinding& binding() const { return tracker.binding(); }

  // The loaded save is bound to the session's slot: its items and checks belong together.
  bool session_matches_save() const {
    return save == Save::Bound && session_seed == binding().seed && session_slot == binding().slot;
  }
  bool active() const { return slot_connected && session_matches_save(); }
  bool cache_is_saves() const {
    return save == Save::Bound && locations_seed == binding().seed &&
           locations_slot == binding().slot;
  }

  void open_log(const LogOwner& owner) {
    if (log.is_open() && log.owner().same_owner(owner)) return;  // keeps what it remembers

    if (cfg.check_log_dir.empty()) {
      log_event(Level::Error, "Config::check_log_dir is not set; checks are not saved");
      log = CheckLog();
      return;
    }

    auto name = owner.unbound() ? CheckLog::unbound_file_name(owner.save_id)
                                : CheckLog::slot_file_name(owner.seed, owner.slot);
    auto result = log.open(cfg.check_log_dir / name, owner);
    forward_log_warnings();
    if (result == CheckLog::OpenResult::Unreadable || result == CheckLog::OpenResult::Failed) {
      log_event(Level::Error, log.error() +
                                  ". Checks are kept in memory and sent, but not saved until it is "
                                  "fixed.");
    }
  }

  void load_locations(const std::string& seed, int slot) {
    if (locations_seed == seed && locations_slot == slot) return;
    locations_seed = seed;
    locations_slot = slot;

    auto path = cfg.cache_dir / LocationCache::file_name(seed, slot);
    std::error_code ec;
    if (!locations.load(path, seed, slot) && std::filesystem::exists(path, ec)) {
      log_event(Level::Warning, path.string() +
                                    " is damaged and is not used; it is rewritten "
                                    "at the next connection");
    }

    fill_names();  // names that were missing when it was written, if known by now
  }

  // Item names still empty in the location cache, from the data packages known now.
  void fill_names() {
    auto filled = locations.fill_names(
        [this](int64_t item, const std::string& game) { return session->item_name(item, game); });
    std::string error;
    if ((filled != 0U) && !locations.write(error)) log_event(Level::Warning, error);
  }

  // The loaded bound save gets the server's list: the session's if it is the save's slot,
  // else the one cached on disk (not live: only for pickup grants).
  void attach_item_list() {
    if (save != Save::Bound) return;
    if (session_matches_save() && session_items.known()) {
      tracker.use_live_list(session_items);
      return;
    }

    const auto& b = binding();
    if (auto items = ItemListCache::load(cfg.cache_dir, b.seed, b.slot)) {
      tracker.use_cached_list(std::move(*items));
    } else {
      tracker.reset_session();
    }
  }

  // The list the save was built from: one on disk whose first N entries match its fingerprint.
  std::optional<std::vector<Item>> old_list() const {
    const auto& b = binding();
    auto n = static_cast<size_t>(b.applied_count);
    for (auto& list : ItemListCache::load_all(cfg.cache_dir, b.seed, b.slot)) {
      if (list.size() >= n && fingerprint(std::span<const Item>(list).first(n)) == b.fingerprint) {
        return std::move(list);
      }
    }
    return std::nullopt;
  }

  ResyncPlan plan() const {
    if (save != Save::Bound || !tracker.ledger().live() || !tracker.rolled_back()) return {};
    if (!resync_ready) {
      ResyncPlan p;
      p.preview.status = ResyncPreview::Status::NotReady;
      return p;
    }

    auto old = old_list();
    return plan_resync(binding(), old ? std::span<const Item>(*old) : std::span<const Item>(),
                       tracker.ledger().items());
  }

  // Writes the session's item list to disk when it changed.
  void cache_session_items() {
    if (!session_items.known() || session_slot < 0) return;
    std::pair<uint64_t, size_t> const now{session_items.generation(), session_items.items().size()};
    if (now == items_cached) return;
    items_cached = now;

    if (!items_cache.is_open()) items_cache.open(cfg.cache_dir, session_seed, session_slot);
    items_cache.update(session_items.items());
    for (auto& w : items_cache.take_warnings()) log_event(Level::Warning, std::move(w));
  }

  // An own-world item at a checked location is offered at once.
  bool grant_at_pickup(int64_t location) {
    if (!cache_is_saves()) return false;
    auto c = locations.lookup(location);
    if (!c || c->player != binding().slot) return false;  // another player's, or a group's
    return tracker.found(location, c->item, c->player, c->flags);
  }
  void grant_logged_pickups() {
    for (auto location : log.checks()) grant_at_pickup(location);
  }

  // What to do about the loaded save now that the session's slot is known. Returns true if the
  // slot should be connected again as the save's own slot.
  bool evaluate_save() {
    switch (save) {
      case Save::None:
        return false;
      case Save::Unbound:
      case Save::Proposed:
        if (declined.contains({session_seed, session_slot})) return false;
        if (!cfg.confirm_bind) {
          bind();
          return false;
        }
        save = Save::Proposed;
        emit(event::BindProposed{.seed = session_seed,
                                 .slot = session_slot,
                                 .slot_name = session_slot_name,
                                 .unbound_checks = log.checks().size()});
        return false;
      case Save::Bound:
        break;
    }

    if (binding().seed != session_seed) {
      report_mismatch(event::BindingProblem::Kind::SeedMismatch, session_seed, session_slot);
      return false;
    }
    if (binding().slot != session_slot) {
      if (session_slot_name != binding().slot_name) return true;  // connect as the save's slot
      report_mismatch(event::BindingProblem::Kind::SlotMismatch, session_seed, session_slot);
    }
    return false;
  }

  void report_mismatch(event::BindingProblem::Kind kind, const std::string& seed, int slot) {
    if (mismatch_reported) return;
    mismatch_reported = true;
    emit(event::BindingProblem{.kind = kind,
                               .save_seed = binding().seed,
                               .server_seed = seed,
                               .save_slot = binding().slot,
                               .server_slot = slot});
  }

  // An unbound save meets its slot: bind it, and merge its own log into the slot's.
  void bind() {
    CheckLog const unbound = std::move(log);
    log = CheckLog();

    SaveBinding b = binding();
    b.seed = session_seed;
    b.slot = session_slot;
    b.slot_name = session_slot_name;
    b.applied_count = 0;
    b.held.clear();
    b.fingerprint = 0;
    std::vector<PickupGrant> given;  // own-world items the game gave itself while unbound
    for (auto p : b.pickups) {
      if (p.player != -1) continue;
      p.player = session_slot;
      given.push_back(p);
    }
    b.pickups = std::move(given);

    tracker.load(b);
    save = Save::Bound;
    mismatch_reported = rollback_reported = false;

    open_log(LogOwner{.seed = b.seed, .slot = b.slot, .slot_name = b.slot_name, .save_id = {}});
    size_t const merged = unbound.is_open() ? log.merge_from(unbound) : 0;
    forward_log_warnings();

    // The unbound log is renamed, never deleted: it shows which slot its checks went to.
    std::error_code ec;
    if (unbound.is_open() && std::filesystem::exists(unbound.path(), ec)) {
      auto target =
          unbound.path().parent_path() / CheckLog::merged_file_name(b.save_id, b.seed, b.slot);
      for (int n = 2; std::filesystem::exists(target, ec); ++n) {
        target = unbound.path().parent_path() /
                 (CheckLog::merged_file_name(b.save_id, b.seed, b.slot) + "." + std::to_string(n));
      }
      std::filesystem::rename(unbound.path(), target, ec);
      if (ec) {
        log_event(Level::Warning, "couldn't rename " + unbound.path().string() +
                                      " after merging it: " + ec.message());
      }
    }

    load_locations(b.seed, b.slot);
    attach_item_list();
    emit(event::SaveBound{.binding = b, .merged_checks = merged});
    recheck();
  }

  // Re-check items now, unless the session is in the middle of a frame (then the tick does).
  void recheck() {
    if (!frame_dirty) announce_items();
  }

  // After a frame (or a save change): detect a rollback, or its end.
  void announce_items() {
    if (save != Save::Bound) return;
    auto verdict = tracker.verify();
    if (!tracker.ledger().live()) verdict = ItemTracker::Verdict::Unknown;  // a cached list

    if (verdict == ItemTracker::Verdict::Shorter || verdict == ItemTracker::Verdict::Different) {
      if (!rollback_reported) {
        rollback_reported = true;
        cache_session_items();  // keep the old list on disk before looking for it
        emit(event::ServerRollback{
            .save_items = binding().applied_count,
            .server_items = static_cast<int64_t>(tracker.ledger().items().size()),
            .resync_available = old_list().has_value()});
      }
    } else if (verdict == ItemTracker::Verdict::Ok && rollback_reported) {
      rollback_reported = false;
      emit(event::ServerRollbackResolved{false});
    }
  }

  // The whole log and the goal, as on every connect. LocationChecks is idempotent.
  void send_everything() {
    if (!active()) return;
    auto ids = valid_ids(log.checks());
    ++resend_round;  // a rollback's re-sync waits for the server to process these
    resync_ready = false;
    session->location_checks(ids);
    if (log.has_goal()) session->status_update(kGoal);
  }

  // Only IDs the slot has; the others are reported and not sent.
  std::vector<int64_t> valid_ids(const std::vector<int64_t>& ids) {
    std::vector<int64_t> out;
    for (auto id : ids) {
      if (slot_locations.contains(id)) {
        out.push_back(id);
      } else {
        log_event(Level::Warning,
                  "location " + std::to_string(id) + " is not one of this slot's; not sent");
      }
    }
    return out;
  }

  void emit_confirmed(int64_t location) {
    std::optional<LocationContents> contents;
    if (cache_is_saves()) contents = locations.lookup(location);
    emit(event::CheckConfirmed{.location = location, .contents = std::move(contents)});
  }
  void release_confirms() {
    names_pending = false;
    for (auto id : std::exchange(deferred_confirms, {})) emit_confirmed(id);
  }

  // The data packages the cache's names need: the own game's, and the receivers' games.
  void request_packages() {
    std::set<std::string> games{cfg.game};
    for (const auto& g : locations.games_without_names()) games.insert(g);

    std::vector<std::string> fetch;
    for (const auto& g : games) {
      if (!g.empty() && !session->has_data_package(g)) fetch.push_back(g);
    }
    packages_requested = {fetch.begin(), fetch.end()};

    if (fetch.empty()) {
      release_confirms();
      return;
    }
    session->request_data_package(fetch);
  }

  std::string hints_key() const {
    return "_read_hints_" + std::to_string(session_team) + "_" + std::to_string(session_slot);
  }
  void learn_hints(const json& hints) {
    if (!hints.is_array()) return;
    for (const auto& h : hints) {
      if (h.is_object() && h.value("finding_player", -1) == session_slot) {
        server_hints.insert(h.value("location", int64_t{0}));
      }
    }
  }

  // ---------------------------------------------------------------- session hooks

  std::optional<std::string> slot_for(const std::string& seed) {
    std::scoped_lock const lock(m);
    if (save == Save::Bound && binding().seed != seed) {
      report_mismatch(event::BindingProblem::Kind::SeedMismatch, seed, -1);
      return std::nullopt;  // never send one multiworld's checks to another
    }
    return save == Save::Bound ? binding().slot_name : slot_name;
  }

  // Returns false: the client passes on what the mod sees itself.
  bool on_event(SessionEvent& e) {
    std::scoped_lock const lock(m);
    std::visit(
        [&](auto& ev) {
          using T = std::decay_t<decltype(ev)>;
          if constexpr (std::is_same_v<T, event::Connected>) {
            on_slot_connected(ev);
          } else if constexpr (std::is_same_v<T, event::Disconnected>) {
            on_disconnected();
          } else if constexpr (std::is_same_v<T, event::ItemsReceived>) {
            on_items(ev);
          } else if constexpr (std::is_same_v<T, event::LocationInfo>) {
            on_scouted(ev);
          } else if constexpr (std::is_same_v<T, event::LocationsChecked>) {
            on_checked(ev.locations);
          } else if constexpr (std::is_same_v<T, event::Retrieved>) {
            on_retrieved(ev);
          } else if constexpr (std::is_same_v<T, event::SetReply>) {
            if (slot_connected && ev.key == hints_key()) {
              learn_hints(json::parse(ev.value, nullptr, false));
            }
            emit(std::move(ev));
          } else if constexpr (std::is_same_v<T, event::DataPackage>) {
            on_data_package(ev.games);
          } else if constexpr (std::is_same_v<T, event::RoomInfo>) {
            // the slot to connect is decided in slot_for()
          } else {
            emit(std::move(ev));  // Refused, PrintJSON, Bounced, Log
          }
        },
        e);
    return false;
  }

  void tick() {
    std::scoped_lock const lock(m);
    if (frame_dirty) {
      frame_dirty = false;
      announce_items();
      cache_session_items();
    }

    if ((log.unwritten() != 0U) && std::chrono::steady_clock::now() >= next_log_retry) {
      next_log_retry = std::chrono::steady_clock::now() + std::chrono::seconds(1);
      log.retry_writes();
      forward_log_warnings();
    }

    if (rollback_reported && slot_connected && probed_round != resend_round) {
      probed_round = resend_round;
      resync_ready = false;
      session->sync();
      session->get({kProbe}, json{{kProbe, static_cast<int64_t>(probed_round)}}.dump());
    }

    send_hints();
  }

  // One LocationScouts (create_as_hint 2) for the locations asked for since the last one.
  void send_hints() {
    if (!slot_connected || !hints_known || hints_wanted.empty()) return;

    std::vector<int64_t> ids;
    for (auto id : std::exchange(hints_wanted, {})) {
      if (!slot_locations.contains(id)) {
        log_event(Level::Warning,
                  "location " + std::to_string(id) + " is not one of this slot's; not hinted");
        continue;
      }
      if (server_hints.contains(id) || server_checked.contains(id) || log.has_check(id) ||
          hints_requested.contains(id)) {
        continue;
      }
      ids.push_back(id);
      hints_requested.insert(id);
    }

    if (ids.empty()) return;
    log_event(Level::Info,
              "asking the server to hint " + std::to_string(ids.size()) + " locations");
    session->location_scouts(ids, 2);
  }

  void on_disconnected() {
    resync_ready = false;
    probed_round = 0;
    hints_known = false;
    hints_requested.clear();
    scout_pending = false;
    release_confirms();  // with what is known

    bool const was = std::exchange(slot_connected, false);
    if (was) emit(event::Disconnected{});
  }

  void on_slot_connected(event::Connected& c) {
    if (c.seed != session_seed || c.slot != session_slot) {  // another room or slot
      session_items.reset();
      items_cache = ItemListCache();
      items_cached = {~0ULL, 0};
      server_checked.clear();
      server_hints.clear();
      mismatch_reported = rollback_reported = false;
    }

    session_seed = c.seed;
    session_team = c.team;
    session_slot = c.slot;
    session_slot_name = c.slot_name;
    slot_connected = true;
    hints_known = false;
    hints_requested.clear();
    session_items.on_connected();  // the full list follows in this frame, if it isn't empty
    server_checked.insert(c.checked_locations.begin(), c.checked_locations.end());
    slot_locations = {c.checked_locations.begin(), c.checked_locations.end()};
    slot_locations.insert(c.missing_locations.begin(), c.missing_locations.end());
    load_locations(c.seed, c.slot);

    bool const reconnect = evaluate_save();
    if (session_matches_save()) tracker.use_live_list(session_items);
    emit(std::move(c));
    frame_dirty = true;

    if (reconnect) {
      session->connect_slot();
      return;
    }

    send_everything();

    // what every location holds (pickup grants and lookups need it), then the hints it has
    names_pending = true;
    scout_pending = true;
    session->location_scouts({slot_locations.begin(), slot_locations.end()}, 0);
    session->get({hints_key()}, json{{kHintsMarker, true}}.dump());
    session->set_notify({hints_key()});
  }

  void on_scouted(const event::LocationInfo& info) {
    std::vector<LocationContents> entries;
    for (const auto& i : info.items) {
      auto game = session->player_game(i.receiver);
      entries.push_back({.location = i.location,
                         .item = i.item,
                         .player = i.receiver,
                         .flags = i.flags,
                         .own_world = i.receiver == session_slot,
                         .item_name = session->item_name(i.item, game).value_or(""),
                         .player_name = session->player_name(i.receiver),
                         .game = game});
    }

    load_locations(session_seed, session_slot);
    std::string error;
    if (!locations.merge(std::move(entries), error)) log_event(Level::Warning, error);
    if (std::exchange(scout_pending, false)) request_packages();
  }

  void on_data_package(const std::vector<std::string>& games) {
    fill_names();
    for (const auto& g : games) packages_requested.erase(g);
    if (names_pending && !scout_pending && packages_requested.empty()) release_confirms();
  }

  void on_retrieved(event::Retrieved& r) {
    auto packet = json::parse(r.packet, nullptr, false);
    if (packet.is_object() && packet.contains(kHintsMarker)) {
      if (auto it = r.keys.find(hints_key()); it != r.keys.end()) {
        learn_hints(json::parse(it->second, nullptr, false));
      }
      hints_known = true;
      return;
    }

    if (!packet.is_object() || !packet.contains(kProbe)) {
      emit(std::move(r));  // the mod's own Get
      return;
    }

    const auto& probe = packet[kProbe];
    if (!probe.is_number_integer() || probe.get<int64_t>() != static_cast<int64_t>(probed_round) ||
        probed_round != resend_round || resync_ready || !rollback_reported) {
      return;  // a stale probe, or nothing to wait for
    }
    resync_ready = true;
    emit(event::ResyncReady{plan().preview.status == ResyncPreview::Status::Available});
  }

  void on_checked(const std::vector<int64_t>& ids) {
    server_checked.insert(ids.begin(), ids.end());
    if (!session_matches_save()) return;

    std::vector<int64_t> ours;
    for (auto id : ids) {
      if (log.has_check(id) && !log.confirmed(id)) ours.push_back(id);
    }
    if (ours.empty()) return;

    log.append_confirmed(ours, text::now_utc());
    forward_log_warnings();

    for (auto id : ours) {
      if (names_pending) {
        deferred_confirms.push_back(id);
      } else {
        emit_confirmed(id);
      }
    }
  }

  void on_items(const event::ItemsReceived& r) {
    if (r.items.empty()) return;
    bool const sync = session_items.on_received(r.index, r.items) == ItemLedger::Result::NeedSync;
    if (session_matches_save() && tracker.ledger().live()) tracker.on_received(r.index, r.items);
    frame_dirty = true;

    if (sync) {
      session->sync();
      send_everything();
    }
  }

  // The game loaded or left a save.
  void on_save_changed() {
    if (!slot_connected) {
      session->connect_slot();  // a seed mismatch may have held the slot connection back
      return;
    }

    bool const reconnect = evaluate_save();
    if (session_matches_save()) attach_item_list();
    recheck();

    if (reconnect) {
      session->connect_slot();
    } else {
      send_everything();
    }
  }
};

// ---------------------------------------------------------------- game-facing API

Client::Client(Config config) : impl_(std::make_unique<Impl>(std::move(config))) {}
Client::~Client() = default;

void Client::connect(std::string server, std::string slot_name, std::string password) {
  std::scoped_lock const lock(impl_->m);
  impl_->slot_name = slot_name;
  impl_->declined.clear();
  impl_->session->connect(std::move(server), std::move(slot_name), std::move(password));
}

void Client::disconnect() { impl_->session->disconnect(); }

ConnectionState Client::state() const { return impl_->session->state(); }

void Client::load_save(const SaveBinding& b) {
  std::scoped_lock const lock(impl_->m);
  auto& i = *impl_;

  SaveBinding binding = b;
  if (binding.save_id.empty()) {
    binding.save_id = SaveBinding::create().save_id;
    i.log_event(Level::Warning, "the save had no save ID; gave it " + binding.save_id +
                                    " (create saves with SaveBinding::create())");
  }

  i.tracker.load(binding);
  i.mismatch_reported = i.rollback_reported = false;

  if (binding.bound()) {
    i.save = Impl::Save::Bound;
    i.open_log(LogOwner{
        .seed = binding.seed, .slot = binding.slot, .slot_name = binding.slot_name, .save_id = {}});
    i.load_locations(binding.seed, binding.slot);
    i.attach_item_list();
    i.grant_logged_pickups();  // own-world items from logged checks the save doesn't have
    i.announce_items();
  } else {
    i.save = Impl::Save::Unbound;
    i.open_log(LogOwner{.seed = {}, .slot = -1, .slot_name = {}, .save_id = binding.save_id});
  }

  i.on_save_changed();
}

void Client::unload_save() {
  std::scoped_lock const lock(impl_->m);
  impl_->save = Impl::Save::None;
  impl_->tracker.load(SaveBinding());
}

SaveBinding Client::binding() const {
  std::scoped_lock const lock(impl_->m);
  return impl_->binding();
}

void Client::confirm_bind() {
  std::scoped_lock const lock(impl_->m);
  auto& i = *impl_;
  if (i.save != Impl::Save::Proposed || !i.slot_connected) return;
  i.bind();
  i.send_everything();
}

void Client::decline_bind() {
  std::scoped_lock const lock(impl_->m);
  auto& i = *impl_;
  if (i.save != Impl::Save::Proposed || !i.slot_connected) return;
  i.declined.insert({i.session_seed, i.session_slot});
  i.save = Impl::Save::Unbound;
}

std::vector<Event> Client::poll() {
  std::scoped_lock const lock(impl_->m);
  return std::exchange(impl_->events, {});
}

// The tracker only offers server entries from a live list of the save's own slot (see
// attach_item_list); a cached list only backs pickup grants.
ItemBatch Client::pending_items(size_t max) {
  std::scoped_lock const lock(impl_->m);
  auto& i = *impl_;
  if (i.save != Impl::Save::Bound || i.frame_dirty) return {};

  auto batch = i.tracker.take(max);
  if (auto absorbed = i.tracker.take_absorbed(); !absorbed.empty()) {
    i.emit(event::PickupsConfirmed{std::move(absorbed)});
  }
  for (auto& w : i.tracker.take_warnings()) i.log_event(Level::Warning, std::move(w));
  return batch;
}

size_t Client::pending_count() const {
  std::scoped_lock const lock(impl_->m);
  if (impl_->save != Impl::Save::Bound) return 0;
  return impl_->tracker.pending();
}

bool Client::mark_applied(int64_t index) {
  std::scoped_lock const lock(impl_->m);
  if (impl_->save != Impl::Save::Bound) return false;
  return impl_->tracker.mark_applied(index);
}

bool Client::mark_held(int64_t index, HoldKind kind, std::string reason) {
  std::scoped_lock const lock(impl_->m);
  if (impl_->save != Impl::Save::Bound) return false;
  return impl_->tracker.mark_held(index, kind, std::move(reason));
}

void Client::retry_held() {
  std::scoped_lock const lock(impl_->m);
  impl_->tracker.retry_held();
}

bool Client::mark_found(int64_t location) {
  std::scoped_lock const lock(impl_->m);
  if (impl_->save != Impl::Save::Bound) return false;
  return impl_->tracker.mark_found(location);
}

std::vector<HeldItem> Client::held_items() const {
  std::scoped_lock const lock(impl_->m);
  auto& i = *impl_;
  std::vector<HeldItem> out;
  const auto& items = i.tracker.ledger().items();
  bool const known = i.save == Impl::Save::Bound && i.tracker.verify() == ItemTracker::Verdict::Ok;

  for (const auto& h : i.binding().held) {
    Item item{.index = h.index};
    if (known && std::cmp_less(h.index, items.size())) {
      item = items[static_cast<size_t>(h.index)];
    }
    out.push_back({.item = item, .kind = h.kind, .reason = h.reason});
  }
  return out;
}

bool Client::received(int64_t index) const {
  std::scoped_lock const lock(impl_->m);
  return impl_->binding().received(index);
}

std::vector<Item> Client::received_items() const {
  std::scoped_lock const lock(impl_->m);
  auto& i = *impl_;
  if (i.save != Impl::Save::Bound || i.tracker.verify() != ItemTracker::Verdict::Ok) return {};
  return i.tracker.ledger().items();
}

bool Client::server_rollback() const {
  std::scoped_lock const lock(impl_->m);
  return impl_->rollback_reported;
}

ResyncPreview Client::preview_resync() const {
  std::scoped_lock const lock(impl_->m);
  return impl_->plan().preview;
}

ResyncPreview Client::resync() {
  std::scoped_lock const lock(impl_->m);
  auto& i = *impl_;
  auto plan = i.plan();
  if (plan.preview.status != ResyncPreview::Status::Available) return plan.preview;

  i.tracker.load(std::move(plan.binding));  // keeps the session's list; held entries are due
  i.rollback_reported = false;
  i.emit(event::ServerRollbackResolved{true});
  for (const auto& w : plan.preview.warnings) i.log_event(Level::Warning, "re-sync: " + w);
  i.announce_items();
  return plan.preview;
}

CheckResult Client::check(int64_t location, OwnItem own_item) {
  std::scoped_lock const lock(impl_->m);
  auto& i = *impl_;
  if (i.save == Impl::Save::None) return CheckResult::NoSave;

  i.log.append_check(location, text::now_utc(), i.cfg.mod_version);  // before sending
  i.forward_log_warnings();

  if (own_item == OwnItem::AlreadyGiven) {
    int64_t item = 0;  // unknown: whichever item the server has there
    auto c = i.cache_is_saves() ? i.locations.lookup(location) : std::nullopt;
    if (c && !c->own_world) {
      i.log_event(Level::Warning, "location " + std::to_string(location) +
                                      " holds another player's item; the game can't have given "
                                      "it, so it is not recorded as given");
    } else {
      if (c) item = c->item;
      i.tracker.given_by_game(location, item);
    }
  }

  if (i.save != Impl::Save::Bound) return CheckResult::SavedUnbound;
  if (own_item == OwnItem::Deliver) i.grant_at_pickup(location);
  if (!i.active()) return CheckResult::SavedOffline;
  i.session->location_checks(i.valid_ids({location}));
  return CheckResult::Sending;
}

void Client::goal() {
  std::scoped_lock const lock(impl_->m);
  auto& i = *impl_;
  if (i.save == Impl::Save::None) return;
  i.log.append_goal(text::now_utc(), i.cfg.mod_version);
  i.forward_log_warnings();
  if (i.active()) i.session->status_update(kGoal);
}

bool Client::collected(int64_t location) const {
  std::scoped_lock const lock(impl_->m);
  auto& i = *impl_;
  if (i.save == Impl::Save::None) return false;
  return i.log.has_check(location) ||
         (i.session_matches_save() && i.server_checked.contains(location));
}

std::vector<int64_t> Client::missing_locations() const {
  std::scoped_lock const lock(impl_->m);
  auto& i = *impl_;
  std::vector<int64_t> out;
  if (i.save != Impl::Save::Bound) return out;

  bool session = i.session_matches_save();
  auto missing = [&](int64_t id) {
    if (!i.log.has_check(id) && !(session && i.server_checked.contains(id))) out.push_back(id);
  };

  if (session) {
    for (auto id : i.slot_locations) missing(id);
  } else if (i.cache_is_saves()) {
    for (auto id : i.locations.locations()) missing(id);  // offline: from the last scout
  }
  return out;
}

std::vector<CheckInfo> Client::checks() const {
  std::scoped_lock const lock(impl_->m);
  auto& i = *impl_;
  std::vector<CheckInfo> out;
  if (i.save == Impl::Save::None) return out;

  bool const session = i.session_matches_save();
  for (const auto& e : i.log.entries()) {
    if (e.kind != LogEntry::Kind::Check) continue;
    bool const confirmed =
        i.log.confirmed(e.location) || (session && i.server_checked.contains(e.location));
    out.push_back({.location = e.location, .time = e.time, .confirmed = confirmed});
  }
  return out;
}

size_t Client::pending_check_count() const {
  size_t n = 0;
  for (const auto& c : checks()) n += c.confirmed ? 0 : 1;
  return n;
}

std::optional<LocationContents> Client::lookup(int64_t location) const {
  std::scoped_lock const lock(impl_->m);
  if (!impl_->cache_is_saves()) return std::nullopt;
  return impl_->locations.lookup(location);
}

void Client::hint_locations(std::vector<int64_t> locations) {
  std::scoped_lock const lock(impl_->m);
  impl_->hints_wanted.insert(locations.begin(), locations.end());
}

std::optional<std::string> Client::item_name(int64_t item, const std::string& game) const {
  return impl_->session->item_name(item, game.empty() ? impl_->cfg.game : game);
}
std::optional<std::string> Client::location_name(int64_t location, const std::string& game) const {
  return impl_->session->location_name(location, game.empty() ? impl_->cfg.game : game);
}
std::string Client::player_name(int slot) const { return impl_->session->player_name(slot); }
std::string Client::player_game(int slot) const { return impl_->session->player_game(slot); }

void Client::say(std::string text) { impl_->session->say(std::move(text)); }
void Client::set_tags(const std::vector<std::string>& tags) { impl_->session->set_tags(tags); }
void Client::bounce(const std::string& data_json, const std::vector<std::string>& games,
                    const std::vector<int>& slots, const std::vector<std::string>& tags) {
  impl_->session->bounce(data_json, games, slots, tags);
}
void Client::get(const std::vector<std::string>& keys, const std::string& extras_json) {
  impl_->session->get(keys, extras_json);
}
void Client::set(std::string key, const std::string& default_json, bool want_reply,
                 const std::string& operations_json) {
  impl_->session->set(std::move(key), default_json, want_reply, operations_json);
}
void Client::set_notify(const std::vector<std::string>& keys) { impl_->session->set_notify(keys); }

}  // namespace gml::archipelago
