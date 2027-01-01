// Copyright 2026 Kyle Bartz
// SPDX-License-Identifier: MIT

// The client: a Session (session.cc) plus the save binding, check log, item tracker and
// caches, with Archipelago's correctness rules wired between them. See SPEC.md.
//
// Locking: `m` guards everything. The session's hooks run on its I/O thread and take `m`; the
// game-facing functions take it on the game thread. Under `m` we may call the session (it only
// queues commands or reads its own state), never the other way round.
#include "gml/archipelago/client.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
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

#include "nlohmann/json.hpp"
#include "nlohmann/json_fwd.hpp"

#include "gml/archipelago/check_log.h"
#include "gml/archipelago/item_list_cache.h"
#include "gml/archipelago/items.h"
#include "gml/archipelago/location_cache.h"
#include "gml/archipelago/session.h"
#include "gml/archipelago/text.h"

namespace gml::archipelago {
namespace {

using json = nlohmann::json;
using Level = event::Log::Level;
constexpr int kGoal = 30;  // ClientStatus.CLIENT_GOAL
constexpr const char* kProbe = "gml_archipelago_probe";
constexpr const char* kHintsMarker = "gml_archipelago_hints";

}  // namespace

// NOLINTNEXTLINE(clang-analyzer-optin.performance.Padding) -- session is last, destroyed first
struct Client::Impl {
  Impl(Config c, std::function<void(Operation)> before)
      : cfg(std::move(c)), before_operation(std::move(before)) {
    if (cfg.cache_dir.empty()) cfg.cache_dir = cfg.check_log_dir;

    SessionConfig sc;
    sc.game = cfg.game;
    sc.uuid = cfg.uuid;
    sc.client_version = cfg.client_version;
    sc.items_handling = 0b111;  // every item from the server: identity, replay and rollback need it
    sc.ca_file = cfg.ca_file;
    sc.data_package_dir = cfg.cache_dir;

    Session::Hooks hooks;
    hooks.event = [this](SessionEvent& e) { return OnEvent(e); };
    hooks.slot = [this](const std::string& seed) { return SlotFor(seed); };
    hooks.tick = [this] {
      Tick();
      if (before_operation) before_operation(Operation::kAfterTick);
    };
    if (before_operation) {
      hooks.before_progress = [this] { before_operation(Operation::kSendProgress); };
      hooks.before_probe = [this] { before_operation(Operation::kQueueProbe); };
      hooks.before_dispatch_progress = [this] { before_operation(Operation::kDispatchProgress); };
      hooks.before_disconnect = [this] { before_operation(Operation::kDisconnect); };
      hooks.before_disconnect_event = [this] { before_operation(Operation::kDisconnectEvent); };
    }

    std::scoped_lock const lock(m);  // the hooks wait for `session`
    // NOLINTNEXTLINE(cppcoreguidelines-owning-memory) -- the constructor is private to Client
    session.reset(new Session(std::move(sc), std::move(hooks)));
  }

  Config cfg;
  std::function<void(Operation)> before_operation;
  mutable std::mutex m;
  std::vector<Event> events;
  std::string slot_name;  // from Connect(), for an unbound save

  enum class Save : uint8_t { kNone, kUnbound, kProposed, kBound } save = Save::kNone;
  uint64_t proposal_id = 0;  // incremented on every BindProposed
  ItemTracker tracker;       // the loaded save's binding, and the session's item list
  CheckLog log;              // the loaded save's: its slot's log, or its own while unbound
  LocationCache locations;
  std::string locations_seed;
  int locations_slot = -1;
  ItemLedger session_items;   // the connected slot's list; the tracker's copy only if it is the
                              // save's slot (else the save's cached list)
  ItemListCache items_cache;  // the session's list on disk (append-only)
  std::pair<uint64_t, size_t> items_cached{~0ULL, 0};  // the list items_cache was updated with

  // The current (or last) slot session, and what it learned.
  uint64_t connection_id = 0;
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
  bool resend_failed = false;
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

  void Emit(Event e) { events.push_back(std::move(e)); }
  void LogEvent(Level level, std::string text) {
    Emit(event::Log{.level = level, .text = std::move(text)});
  }
  void ReportOperationError(const char* message) noexcept {
    try {
      LogEvent(Level::kError, message);
    } catch (...) {
      return;  // There may also be no storage available for a diagnostic.
    }
  }
  void ForwardLogWarnings() {
    for (auto& w : log.TakeWarnings()) LogEvent(Level::kWarning, std::move(w));
  }
  void ForwardItemWarnings() {
    auto& warnings = tracker.warnings_;
    auto warning = warnings.begin();
    try {
      for (; warning != warnings.end(); ++warning) {
        if (before_operation) before_operation(Operation::kReportItemWarning);
        auto& queued = events.emplace_back(event::Log{.level = Level::kWarning, .text = {}});
        std::get<event::Log>(queued).text = std::move(*warning);
      }
    } catch (...) {
      // Remove only warnings whose events were queued.
      warnings.erase(warnings.begin(), warning);
      return;
    }
    warnings.clear();
  }
  void PublishPickupConfirmations() {
    if (!tracker.HasAbsorbed()) return;

    try {
      if (before_operation) before_operation(Operation::kPublishPickupConfirmation);
      events.emplace_back(event::PickupsConfirmed{});
    } catch (...) {
      // If event storage cannot grow, leave the confirmations for a later pull.
      return;
    }
    std::get<event::PickupsConfirmed>(events.back()).items = tracker.TakeAbsorbed();
  }
  const SaveBinding& Binding() const { return tracker.Binding(); }

  // The loaded save is bound to the session's slot: its items and checks belong together.
  bool SessionMatchesSave() const {
    return save == Save::kBound && session_seed == Binding().seed && session_slot == Binding().slot;
  }
  bool Active() const {
    return slot_connected && SessionMatchesSave() && session->IsConnected(connection_id);
  }
  bool CacheIsSaves() const {
    return save == Save::kBound && locations_seed == Binding().seed &&
           locations_slot == Binding().slot;
  }

  void OpenLog(CheckLog& destination, const LogOwner& owner) {
    if (destination.IsOpen() && destination.Owner().SameOwner(owner)) return;

    if (cfg.check_log_dir.empty()) {
      LogEvent(Level::kError, "Config::check_log_dir is not set; checks are not saved");
      destination = CheckLog();
      return;
    }

    auto name = owner.Unbound() ? CheckLog::UnboundFileName(owner.save_id)
                                : CheckLog::SlotFileName(owner.seed, owner.slot);
    auto result = destination.Open(cfg.check_log_dir / name, owner);
    for (auto& warning : destination.TakeWarnings()) LogEvent(Level::kWarning, std::move(warning));
    if (result == CheckLog::OpenResult::kUnreadable || result == CheckLog::OpenResult::kFailed) {
      LogEvent(Level::kError, destination.Error() +
                                  ". Checks are kept in memory and sent, but not saved until it is "
                                  "fixed.");
    }
  }

  void LoadLocations(const std::string& seed, int slot) {
    if (locations_seed == seed && locations_slot == slot) return;
    std::string next_seed = seed;
    if (before_operation) before_operation(Operation::kLoadLocations);
    auto path = cfg.cache_dir / LocationCache::FileName(seed, slot);
    LocationCache next;
    std::error_code ec;
    if (!next.Load(path, seed, slot) && std::filesystem::exists(path, ec)) {
      LogEvent(Level::kWarning, path.string() +
                                    " is damaged and is not used; it is rewritten "
                                    "at the next connection");
    }

    static_assert(std::is_nothrow_move_assignable_v<LocationCache>);
    locations = std::move(next);
    locations_seed.swap(next_seed);
    locations_slot = slot;
    FillNames();  // names that were missing when it was written, if known by now
  }

  // Item names still empty in the location cache, from the data packages known now.
  void FillNames() {
    auto filled = locations.FillNames(
        [this](int64_t item, const std::string& game) { return session->ItemName(item, game); });
    std::string error;
    if ((filled != 0U) && !locations.Write(error)) LogEvent(Level::kWarning, error);
  }

  // The loaded bound save gets the server's list: the session's if it is the save's slot,
  // else the one cached on disk (not live: only for pickup grants).
  void AttachItemList() {
    if (save != Save::kBound) return;
    if (SessionMatchesSave() && session_items.Known()) {
      tracker.UseLiveList(session_items);
      return;
    }

    const auto& b = Binding();
    if (auto items = ItemListCache::Load(cfg.cache_dir, b.seed, b.slot)) {
      tracker.UseCachedList(std::move(*items));
    } else {
      tracker.ResetSession();
    }
  }

  // The list the save was built from: one on disk whose first N entries match its fingerprint.
  std::optional<std::vector<Item>> OldList() const {
    const auto& b = Binding();
    auto n = static_cast<size_t>(b.applied_count);
    for (auto& list : ItemListCache::LoadAll(cfg.cache_dir, b.seed, b.slot)) {
      if (list.size() >= n && Fingerprint(std::span<const Item>(list).first(n)) == b.fingerprint) {
        return std::move(list);
      }
    }
    return std::nullopt;
  }

  ResyncPlan Plan(std::vector<size_t>* held_warning_offsets = nullptr) const {
    if (save != Save::kBound || !tracker.Ledger().Live() || !tracker.RolledBack()) return {};
    if (!resync_ready || !Active() || session->ProgressDispatchFailed(connection_id)) {
      ResyncPlan p;
      p.preview.status = ResyncPreview::Status::kNotReady;
      return p;
    }

    auto old = OldList();
    return ItemTracker::BuildResyncPlan(Binding(),
                                        old ? std::span<const Item>(*old) : std::span<const Item>(),
                                        tracker.Ledger().Items(), held_warning_offsets);
  }

  // Writes the session's item list to disk when it changed.
  void CacheSessionItems() {
    if (!session_items.Known() || session_slot < 0) return;
    std::pair<uint64_t, size_t> const now{session_items.Generation(), session_items.Items().size()};
    if (now == items_cached) return;
    items_cached = now;

    if (!items_cache.IsOpen()) items_cache.Open(cfg.cache_dir, session_seed, session_slot);
    items_cache.Update(session_items.Items());
    for (auto& w : items_cache.TakeWarnings()) LogEvent(Level::kWarning, std::move(w));
  }

  // An own-world item at a checked location is offered at once.
  bool GrantAtPickup(int64_t location) {
    if (!CacheIsSaves()) return false;
    auto c = locations.Lookup(location);
    if (!c || c->player != Binding().slot) return false;  // another player's, or a group's
    return tracker.Found(location, c->item, c->player, c->flags);
  }
  void GrantLoggedPickups() {
    for (auto location : log.Checks()) GrantAtPickup(location);
  }

  // What to do about the loaded save now that the session's slot is known. Returns true if the
  // slot should be connected again as the save's own slot.
  bool EvaluateSave() {
    if (!session->IsConnected(connection_id)) return false;
    switch (save) {
      case Save::kNone:
        return false;
      case Save::kUnbound:
      case Save::kProposed:
        if (!cfg.confirm_bind) {
          TryBind();
        } else {
          ProposeBinding();
        }
        return false;
      case Save::kBound:
        break;
    }

    if (Binding().seed != session_seed) {
      ReportMismatch(event::BindingProblem::Kind::kSeedMismatch, session_seed, session_slot);
      return false;
    }
    if (Binding().slot != session_slot) {
      if (session_slot_name != Binding().slot_name) return true;  // connect as the save's slot
      ReportMismatch(event::BindingProblem::Kind::kSlotMismatch, session_seed, session_slot);
    }
    return false;
  }

  void ReportMismatch(event::BindingProblem::Kind kind, const std::string& seed, int slot) {
    if (mismatch_reported) return;
    mismatch_reported = true;
    Emit(event::BindingProblem{.kind = kind,
                               .save_seed = Binding().seed,
                               .server_seed = seed,
                               .save_slot = Binding().slot,
                               .server_slot = slot});
  }

  void ProposeBinding() noexcept {
    // An old ID must never become usable with the new save or connection.
    save = Save::kUnbound;
    try {
      if (declined.contains({session_seed, session_slot})) return;
      if (before_operation) before_operation(Operation::kPropose);
      const auto next_id = proposal_id + 1;
      Emit(event::BindProposed{.seed = session_seed,
                               .slot = session_slot,
                               .slot_name = session_slot_name,
                               .unbound_checks = log.Checks().size(),
                               .proposal_id = next_id});
      proposal_id = next_id;
      save = Save::kProposed;
    } catch (...) {
      ReportOperationError("could not prepare an Archipelago binding proposal");
    }
  }

  void TryBind() noexcept {
    try {
      Bind();
    } catch (...) {
      ReportOperationError("could not complete the Archipelago binding decision");
    }
  }

  static bool HasNewProgress(std::span<const LogEntry> source, const CheckLog& known) {
    return std::ranges::any_of(source, [&](const LogEntry& entry) {
      return (entry.kind == LogEntry::Kind::kCheck && !known.HasCheck(entry.location)) ||
             (entry.kind == LogEntry::Kind::kGoal && !known.HasGoal());
    });
  }

  [[nodiscard]] bool RefreshBindingLog() {
    CheckLog fresh;
    OpenLog(fresh, log.Owner());
    if (fresh.Writable()) fresh.MergeFrom(log);
    if (!fresh.Writable() || fresh.Unwritten() != 0) {
      ReportOperationError("could not complete the Archipelago binding decision");
      return false;
    }

    const bool new_progress = HasNewProgress(fresh.Entries(), log);
    // The game must see newly recovered checks before it can approve this slot.
    log.Swap(fresh);
    if (new_progress && cfg.confirm_bind) {
      ProposeBinding();
      return false;
    }
    return true;
  }

  [[nodiscard]] bool DestinationReady(CheckLog& bound) {
    if (bound.ReplacementInstalled()) return true;
    if (!bound.Writable() || bound.Unwritten() != 0 || !bound.FileUnchanged()) return false;
    if (log.Entries().empty()) return true;

    // The merge added nothing. Verify that the existing file still contains the checks.
    CheckLog durable;
    OpenLog(durable, bound.Owner());
    if (!durable.Writable() || HasNewProgress(log.Entries(), durable)) return false;
    bound.Swap(durable);
    return true;
  }

  // An unbound save meets its slot: bind it, and merge its own log into the slot's.
  void Bind() {
    if (log.IsOpen() && !RefreshBindingLog()) return;

    SaveBinding b = Binding();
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
    ItemLedger live_items = session_items;

    // Keep the active log and proposal until the new log and SaveBound event are ready.
    CheckLog bound;
    OpenLog(bound,
            LogOwner{.seed = b.seed, .slot = b.slot, .slot_name = b.slot_name, .save_id = {}});
    events.reserve(events.size() + 1);
    event::SaveBound bound_event{.binding = b, .merged_checks = 0};
    if (before_operation) before_operation(Operation::kBind);
    bool merge_interrupted = false;
    if (log.IsOpen()) {
      if (!log.FileUnchanged()) {
        ReportOperationError("could not complete the Archipelago binding decision");
        return;
      }

      try {
        bound_event.merged_checks = bound.MergeFrom(log);
        if (before_operation) before_operation(Operation::kAfterLogMerge);
      } catch (...) {
        if (!bound.ReplacementInstalled()) throw;
        merge_interrupted = true;
      }
      if (!DestinationReady(bound)) {
        ReportOperationError("could not complete the Archipelago binding decision");
        return;
      }
    }

    // Poll cannot see this event before the commit under m.
    Emit(std::move(bound_event));
    log.Swap(bound);
    static_assert(std::is_nothrow_move_constructible_v<SaveBinding>);
    static_assert(std::is_nothrow_move_assignable_v<SaveBinding>);
    tracker.Load(std::move(b));  // no held entries to allocate
    static_assert(std::is_nothrow_move_assignable_v<ItemLedger>);
    tracker.UseLiveList(std::move(live_items));
    save = Save::kBound;
    mismatch_reported = rollback_reported = false;

    ForwardLogWarnings();
    FinishBinding(bound, merge_interrupted);
  }

  void FinishBinding(const CheckLog& unbound, bool merge_interrupted) {
    if (before_operation) before_operation(Operation::kAfterBind);
    const auto& b = Binding();
    // The unbound log is renamed, never deleted: it shows which slot its checks went to.
    std::error_code ec;
    if (unbound.IsOpen() && (merge_interrupted || log.Unwritten() != 0 || !log.FileUnchanged() ||
                             !unbound.FileUnchanged())) {
      LogEvent(Level::kWarning, "could not verify the completed check merge; kept the unbound log");
    } else if (unbound.IsOpen() && std::filesystem::exists(unbound.Path(), ec)) {
      auto target =
          unbound.Path().parent_path() / CheckLog::MergedFileName(b.save_id, b.seed, b.slot);
      for (int n = 2; std::filesystem::exists(target, ec); ++n) {
        target = unbound.Path().parent_path() /
                 (CheckLog::MergedFileName(b.save_id, b.seed, b.slot) + "." + std::to_string(n));
      }
      std::filesystem::rename(unbound.Path(), target, ec);
      if (ec) {
        LogEvent(Level::kWarning, "couldn't rename " + unbound.Path().string() +
                                      " after merging it: " + ec.message());
      }
    }

    LoadLocations(b.seed, b.slot);
    Recheck();
  }

  // Re-check items now, unless the session is in the middle of a frame (then the tick does).
  void Recheck() {
    if (!frame_dirty) AnnounceItems();
  }

  // After a frame (or a save change): detect a rollback, or its end.
  void AnnounceItems() {
    if (save != Save::kBound) return;
    auto verdict = tracker.Verify();
    if (!tracker.Ledger().Live()) verdict = ItemTracker::Verdict::kUnknown;  // a cached list

    if (verdict == ItemTracker::Verdict::kShorter || verdict == ItemTracker::Verdict::kDifferent) {
      if (!rollback_reported) {
        rollback_reported = true;
        CacheSessionItems();  // keep the old list on disk before looking for it
        Emit(event::ServerRollback{
            .save_items = Binding().applied_count,
            .server_items = static_cast<int64_t>(tracker.Ledger().Items().size()),
            .resync_available = OldList().has_value()});
      }
    } else if (verdict == ItemTracker::Verdict::kOk && rollback_reported) {
      rollback_reported = false;
      Emit(event::ServerRollbackResolved{false});
    }
  }

  // The whole log and the goal, as on every connect. LocationChecks is idempotent.
  void SendEverything() {
    if (!Active()) return;
    resync_ready = false;
    resend_failed = true;
    try {
      if (QueueProgress(log.Checks(), log.HasGoal() ? std::optional(kGoal) : std::nullopt, true)) {
        resend_failed = false;
        ++resend_round;  // re-sync waits for the server to process these
      }
    } catch (...) {
      ProgressFailed();
    }
  }

  [[nodiscard]] bool QueueProgress(std::span<const int64_t> ids, std::optional<int> status,
                                   bool is_resend = false) noexcept {
    try {
      if (before_operation) before_operation(Operation::kPrepareProgress);
      if (session->QueueProgress(connection_id, ValidIds(ids), status, is_resend)) return true;
    } catch (...) {
      ProgressFailed();
      return false;
    }
    ProgressFailed();
    return false;
  }

  void ProgressFailed() noexcept {
    resync_ready = false;
    resend_failed = true;
    ReportOperationError("could not queue Archipelago progress for this connection");
  }

  // Only IDs the slot has; the others are reported and not sent.
  std::vector<int64_t> ValidIds(std::span<const int64_t> ids) {
    std::vector<int64_t> out;
    for (auto id : ids) {
      if (slot_locations.contains(id)) {
        out.push_back(id);
      } else {
        LogEvent(Level::kWarning,
                 "location " + std::to_string(id) + " is not one of this slot's; not sent");
      }
    }
    return out;
  }

  [[nodiscard]] std::optional<LocationContents> LookupLocation(int64_t location) {
    if (!CacheIsSaves()) return std::nullopt;
    auto contents = locations.Lookup(location);
    if (contents && contents->item_name.empty()) {
      try {
        if (before_operation) before_operation(Operation::kFallbackName);
        if (auto name = session->ItemName(contents->item, contents->game)) {
          contents->item_name = std::move(*name);
        }
      } catch (...) {
        ReportOperationError("could not look up the Archipelago item name");
        return contents;  // The check can still be reported with its item ID.
      }
    }
    return contents;
  }

  void EmitConfirmed(int64_t location) {
    Emit(event::CheckConfirmed{.location = location, .contents = LookupLocation(location)});
  }
  void ReleaseConfirms() {
    names_pending = false;
    for (auto id : std::exchange(deferred_confirms, {})) EmitConfirmed(id);
  }

  // The data packages the cache's names need: the own game's, and the receivers' games.
  void RequestPackages() {
    std::set<std::string> games{cfg.game};
    if (locations_seed == session_seed && locations_slot == session_slot) {
      for (const auto& g : locations.GamesWithoutNames()) games.insert(g);
    }

    std::vector<std::string> fetch;
    for (const auto& g : games) {
      if (!g.empty() && !session->HasDataPackage(g)) fetch.push_back(g);
    }
    packages_requested = {fetch.begin(), fetch.end()};

    if (fetch.empty()) {
      ReleaseConfirms();
      return;
    }
    session->RequestDataPackage(fetch);
  }

  std::string HintsKey() const {
    return "_read_hints_" + std::to_string(session_team) + "_" + std::to_string(session_slot);
  }
  void LearnHints(const json& hints) {
    if (!hints.is_array()) return;
    for (const auto& h : hints) {
      if (h.is_object() && h.value("finding_player", -1) == session_slot) {
        server_hints.insert(h.value("location", int64_t{0}));
      }
    }
  }

  // ---------------------------------------------------------------- session hooks

  std::optional<std::string> SlotFor(const std::string& seed) {
    std::scoped_lock const lock(m);
    if (save == Save::kBound && Binding().seed != seed) {
      ReportMismatch(event::BindingProblem::Kind::kSeedMismatch, seed, -1);
      return std::nullopt;  // never send one multiworld's checks to another
    }
    return save == Save::kBound ? Binding().slot_name : slot_name;
  }

  // Returns false: the client passes on what the mod sees itself.
  bool OnEvent(SessionEvent& e) {
    std::scoped_lock const lock(m);
    std::visit(
        [&](auto& ev) {
          using T = std::decay_t<decltype(ev)>;
          if constexpr (std::is_same_v<T, event::Connected>) {
            OnSlotConnected(ev);
          } else if constexpr (std::is_same_v<T, event::Disconnected>) {
            OnDisconnected();
          } else if constexpr (std::is_same_v<T, event::ItemsReceived>) {
            OnItems(ev);
          } else if constexpr (std::is_same_v<T, event::LocationInfo>) {
            OnScouted(ev);
          } else if constexpr (std::is_same_v<T, event::LocationsChecked>) {
            OnChecked(ev.locations);
          } else if constexpr (std::is_same_v<T, event::Retrieved>) {
            OnRetrieved(ev);
          } else if constexpr (std::is_same_v<T, event::SetReply>) {
            if (slot_connected && ev.key == HintsKey()) {
              LearnHints(json::parse(ev.value, nullptr, false));
            }
            Emit(std::move(ev));
          } else if constexpr (std::is_same_v<T, event::DataPackage>) {
            OnDataPackage(ev.games);
          } else if constexpr (std::is_same_v<T, event::RoomInfo>) {
            // the slot to connect is decided in SlotFor()
          } else {
            Emit(std::move(ev));  // Refused, PrintJSON, Bounced, Log
          }
        },
        e);
    return false;
  }

  void Tick() {
    std::scoped_lock const lock(m);
    if (frame_dirty) {
      frame_dirty = false;
      AnnounceItems();
      CacheSessionItems();
    }

    if ((log.Unwritten() != 0U) && std::chrono::steady_clock::now() >= next_log_retry) {
      next_log_retry = std::chrono::steady_clock::now() + std::chrono::seconds(1);
      log.RetryWrites();
      ForwardLogWarnings();
    }

    if (rollback_reported && Active() && !resend_failed && probed_round != resend_round) {
      QueueResyncProbe();
    }

    SendHints();
  }

  void QueueResyncProbe() noexcept {
    resync_ready = false;
    try {
      if (before_operation) before_operation(Operation::kPrepareProbe);
      if (session->QueueProbe(connection_id, kProbe, resend_round)) {
        probed_round = resend_round;
        return;
      }
    } catch (...) {
      resend_failed = true;
      ReportOperationError("could not queue the Archipelago readiness probe");
      return;
    }
    resend_failed = true;
    ReportOperationError("could not queue the Archipelago readiness probe");
  }

  // One LocationScouts (create_as_hint 2) for the locations asked for since the last one.
  void SendHints() {
    if (!slot_connected || !hints_known || hints_wanted.empty()) return;

    std::vector<int64_t> ids;
    for (auto id : std::exchange(hints_wanted, {})) {
      if (!slot_locations.contains(id)) {
        LogEvent(Level::kWarning,
                 "location " + std::to_string(id) + " is not one of this slot's; not hinted");
        continue;
      }
      if (server_hints.contains(id) || server_checked.contains(id) || log.HasCheck(id) ||
          hints_requested.contains(id)) {
        continue;
      }
      ids.push_back(id);
      hints_requested.insert(id);
    }

    if (ids.empty()) return;
    LogEvent(Level::kInfo,
             "asking the server to hint " + std::to_string(ids.size()) + " locations");
    session->LocationScouts(ids, 2);
  }

  void OnDisconnected() {
    resync_ready = false;
    probed_round = 0;
    hints_known = false;
    hints_requested.clear();
    scout_pending = false;
    ReleaseConfirms();  // with what is known

    bool const was = std::exchange(slot_connected, false);
    if (was) Emit(event::Disconnected{});
  }

  void OnSlotConnected(event::Connected& c) {
    // Retain the handshake as the owner of its frame's items and confirmations even
    // if the session is retiring. A retiring slot cannot make a proposal or send.
    // A declined room may reconnect without producing another proposal.
    if (save == Save::kProposed) save = Save::kUnbound;
    if (c.seed != session_seed || c.slot != session_slot) {  // another room or slot
      session_items.Reset();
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
    connection_id = c.connection_id;
    slot_connected = true;
    hints_known = false;
    hints_requested.clear();
    session_items.OnConnected();  // the full list follows in this frame, if it isn't empty
    server_checked.insert(c.checked_locations.begin(), c.checked_locations.end());
    slot_locations = {c.checked_locations.begin(), c.checked_locations.end()};
    slot_locations.insert(c.missing_locations.begin(), c.missing_locations.end());
    try {
      LoadLocations(c.seed, c.slot);
    } catch (...) {
      ReportOperationError("could not load the Archipelago location cache");
    }

    const bool was_bound = save == Save::kBound;
    bool const reconnect = EvaluateSave();
    if (was_bound && SessionMatchesSave()) tracker.UseLiveList(session_items);
    Emit(std::move(c));
    frame_dirty = true;

    if (!session->IsConnected(connection_id)) return;
    if (reconnect) {
      session->ConnectSlot();
      return;
    }

    SendEverything();

    // what every location holds (pickup grants and lookups need it), then the hints it has
    names_pending = true;
    scout_pending = true;
    session->LocationScouts({slot_locations.begin(), slot_locations.end()}, 0);
    session->Get({HintsKey()}, json{{kHintsMarker, true}}.dump());
    session->SetNotify({HintsKey()});
  }

  void OnScouted(const event::LocationInfo& info) {
    try {
      std::vector<LocationContents> entries;
      for (const auto& i : info.items) {
        auto game = session->PlayerGame(i.receiver);
        entries.push_back({.location = i.location,
                           .item = i.item,
                           .player = i.receiver,
                           .flags = i.flags,
                           .own_world = i.receiver == session_slot,
                           .item_name = session->ItemName(i.item, game).value_or(""),
                           .player_name = session->PlayerName(i.receiver),
                           .game = game});
      }

      LoadLocations(session_seed, session_slot);
      std::string error;
      if (!locations.Merge(std::move(entries), error)) LogEvent(Level::kWarning, error);
    } catch (...) {
      ReportOperationError("could not update the Archipelago location cache");
    }
    if (std::exchange(scout_pending, false)) RequestPackages();
  }

  void OnDataPackage(const std::vector<std::string>& games) {
    try {
      if (before_operation) before_operation(Operation::kPackageNames);
      FillNames();
    } catch (...) {
      ReportOperationError("could not update cached Archipelago names");
    }
    for (const auto& g : games) packages_requested.erase(g);
    if (names_pending && !scout_pending && packages_requested.empty()) ReleaseConfirms();
  }

  void OnRetrieved(event::Retrieved& r) {
    auto packet = json::parse(r.packet, nullptr, false);
    if (packet.is_object() && packet.contains(kHintsMarker)) {
      if (auto it = r.keys.find(HintsKey()); it != r.keys.end()) {
        LearnHints(json::parse(it->second, nullptr, false));
      }
      hints_known = true;
      return;
    }

    if (!packet.is_object() || !packet.contains(kProbe)) {
      Emit(std::move(r));  // the mod's own Get
      return;
    }

    if (!Active() || session->ProgressDispatchFailed(connection_id)) return;
    const auto& probe = packet[kProbe];
    if (!probe.is_number_integer() || probe.get<int64_t>() != static_cast<int64_t>(probed_round) ||
        probed_round != resend_round || resend_failed || resync_ready || !rollback_reported) {
      return;  // a stale probe, or nothing to wait for
    }
    resync_ready = true;
    Emit(event::ResyncReady{Plan().preview.status == ResyncPreview::Status::kAvailable});
  }

  void OnChecked(const std::vector<int64_t>& ids) {
    server_checked.insert(ids.begin(), ids.end());
    if (!SessionMatchesSave()) return;

    std::vector<int64_t> ours;
    for (auto id : ids) {
      if (log.HasCheck(id) && !log.Confirmed(id)) ours.push_back(id);
    }
    if (ours.empty()) return;

    log.AppendConfirmed(ours, text::NowUtc());
    ForwardLogWarnings();

    for (auto id : ours) {
      if (names_pending) {
        deferred_confirms.push_back(id);
      } else {
        EmitConfirmed(id);
      }
    }
  }

  void OnItems(const event::ItemsReceived& r) {
    if (r.items.empty()) return;
    bool const sync = session_items.OnReceived(r.index, r.items) == ItemLedger::Result::kNeedSync;
    if (SessionMatchesSave() && tracker.Ledger().Live()) tracker.OnReceived(r.index, r.items);
    frame_dirty = true;

    if (sync) {
      session->Sync();
      SendEverything();
    }
  }

  [[nodiscard]] bool CanAnswerBind() const {
    return save == Save::kProposed && session->IsConnected(connection_id);
  }

  void ConfirmBind() {
    TryBind();
    SendEverything();
  }

  void DeclineBind() {
    declined.insert({session_seed, session_slot});
    save = Save::kUnbound;
  }

  void InstallSave(SaveBinding binding) {
    if (binding.save_id.empty()) {
      binding.save_id = SaveBinding::Create().save_id;
      LogEvent(Level::kWarning, "the save had no save ID; gave it " + binding.save_id);
    }

    ItemTracker replacement;
    if (before_operation) before_operation(Operation::kLoadSave);
    replacement.Load(binding);
    const auto owner =
        binding.Bound()
            ? LogOwner{.seed = binding.seed,
                       .slot = binding.slot,
                       .slot_name = binding.slot_name,
                       .save_id = {}}
            : LogOwner{.seed = {}, .slot = -1, .slot_name = {}, .save_id = binding.save_id};
    const bool same_log = log.IsOpen() && log.Owner().SameOwner(owner);
    std::optional<CheckLog> prior_log;
    if (!same_log || owner.Unbound()) {
      prior_log.emplace();
      OpenLog(*prior_log, owner);
      if (same_log && log.Writable() && !prior_log->Writable()) {
        prior_log.reset();
      } else {
        if (same_log) prior_log->MergeFrom(log);
        log.Swap(*prior_log);
      }
    }

    try {
      AttachSave(std::move(replacement), binding);
    } catch (...) {
      if (prior_log) log.Swap(*prior_log);
      throw;
    }
  }

  void AttachSave(ItemTracker&& replacement, const SaveBinding& binding) {
    static_assert(std::is_nothrow_move_assignable_v<ItemTracker>);
    tracker = std::move(replacement);
    mismatch_reported = rollback_reported = false;
    resync_ready = false;
    save = binding.Bound() ? Save::kBound : Save::kUnbound;
    if (binding.Bound()) {
      if (before_operation) before_operation(Operation::kAttachSave);
      LoadLocations(binding.seed, binding.slot);
      AttachItemList();
      GrantLoggedPickups();
      AnnounceItems();
    }
    OnSaveChanged();
  }

  void DetachSave() noexcept {
    save = Save::kNone;
    tracker.ResetSession();
    tracker.Load(SaveBinding());
    mismatch_reported = rollback_reported = resync_ready = false;
  }

  // The game loaded or left a save.
  void OnSaveChanged() {
    if (!slot_connected) {
      session->ConnectSlot();  // a seed mismatch may have held the slot connection back
      return;
    }

    bool const reconnect = EvaluateSave();
    Recheck();

    if (reconnect) {
      session->ConnectSlot();
    } else {
      SendEverything();
    }
  }
};

// ---------------------------------------------------------------- game-facing API

Client::Client(Config config) : Client(std::move(config), {}) {}
Client::Client(Config config, std::function<void(Operation)> before_operation)
    : impl_(std::make_unique<Impl>(std::move(config), std::move(before_operation))) {}
Client::~Client() = default;

void Client::Connect(std::string server, std::string slot_name, std::string password) {
  if (RequestConnect(std::move(server), std::move(slot_name), std::move(password))) return;
  try {
    std::scoped_lock const lock(impl_->m);
    impl_->ReportOperationError("could not queue Archipelago connection change");
  } catch (...) {
    return;
  }
}

bool Client::RequestConnect(std::string server, std::string slot_name,
                            std::string password) noexcept {
  try {
    std::scoped_lock const lock(impl_->m);
    auto& i = *impl_;
    if (i.before_operation) i.before_operation(Operation::kConnect);
    if (!i.session->TryConnect({.server = std::move(server),
                                .slot_name = slot_name,
                                .password = std::move(password)})) {
      return false;
    }
    i.resync_ready = false;
    i.slot_name.swap(slot_name);
    i.declined.clear();
    if (i.save == Impl::Save::kProposed) i.save = Impl::Save::kUnbound;
  } catch (...) {
    return false;
  }
  return true;
}

void Client::Disconnect() {
  if (RequestDisconnect()) return;
  try {
    std::scoped_lock const lock(impl_->m);
    impl_->ReportOperationError("could not queue Archipelago connection change");
  } catch (...) {
    return;
  }
}

bool Client::RequestDisconnect() noexcept {
  try {
    std::scoped_lock const lock(impl_->m);
    auto& i = *impl_;
    if (!i.session->TryDisconnect()) return false;
    i.resync_ready = false;
    if (i.save == Impl::Save::kProposed) i.save = Impl::Save::kUnbound;
  } catch (...) {
    return false;
  }
  return true;
}

ConnectionState Client::State() const { return impl_->session->State(); }

bool Client::IsConnected(uint64_t connection_id) const noexcept {
  try {
    return impl_->session->IsConnected(connection_id);
  } catch (...) {
    return false;
  }
}

bool Client::IsDisconnected() const noexcept {
  try {
    return impl_->session->IsDisconnected();
  } catch (...) {
    return false;
  }
}

void Client::LoadSave(const SaveBinding& b) {
  std::scoped_lock const lock(impl_->m);
  auto& i = *impl_;
  i.save = Impl::Save::kNone;
  try {
    i.InstallSave(b);
  } catch (...) {
    i.DetachSave();
    i.ReportOperationError("could not complete the Archipelago save load");
  }
}

void Client::UnloadSave() {
  std::scoped_lock const lock(impl_->m);
  impl_->DetachSave();
}

SaveBinding Client::Binding() const {
  std::scoped_lock const lock(impl_->m);
  return impl_->save == Impl::Save::kNone ? SaveBinding() : impl_->Binding();
}

void Client::ConfirmBind() { (void)AnswerCurrentBind(std::nullopt, BindDecision::kConfirm); }

void Client::DeclineBind() { (void)AnswerCurrentBind(std::nullopt, BindDecision::kDecline); }

bool Client::IsProposalCurrent(uint64_t proposal_id) const noexcept {
  try {
    std::scoped_lock const lock(impl_->m);
    return impl_->proposal_id == proposal_id && impl_->CanAnswerBind();
  } catch (...) {
    return false;
  }
}

bool Client::AnswerBind(uint64_t proposal_id, BindDecision decision) noexcept {
  return AnswerCurrentBind(proposal_id, decision);
}

bool Client::AnswerCurrentBind(std::optional<uint64_t> proposal_id,
                               BindDecision decision) noexcept {
  // The bool reports whether the answer reached a current proposal. Log operational errors
  // separately so the game can still persist a binding if follow-up work failed after commit.
  bool answered = false;
  try {
    std::scoped_lock const lock(impl_->m);
    auto& i = *impl_;
    if ((proposal_id && i.proposal_id != *proposal_id) || !i.CanAnswerBind()) return false;
    answered = true;
    try {
      switch (decision) {
        case BindDecision::kConfirm:
          i.ConfirmBind();
          break;
        case BindDecision::kDecline:
          i.DeclineBind();
          break;
      }
    } catch (...) {
      i.ReportOperationError("could not complete the Archipelago binding decision");
    }
  } catch (...) {
    // Acquiring the lock or allocating the diagnostic can also fail.
    return answered;
  }
  return true;
}

std::vector<Event> Client::Poll() {
  std::scoped_lock const lock(impl_->m);
  return std::exchange(impl_->events, {});
}

// The tracker only offers server entries from a live list of the save's own slot (see
// AttachItemList); a cached list only backs pickup grants.
ItemBatch Client::PendingItems(size_t max) {
  std::scoped_lock const lock(impl_->m);
  auto& i = *impl_;
  if (i.save != Impl::Save::kBound || i.frame_dirty) return {};

  auto batch = i.tracker.TakeWithConfirmationHook(max, [&i] {
    if (i.before_operation) i.before_operation(Operation::kConfirmPickup);
  });
  i.PublishPickupConfirmations();
  i.ForwardItemWarnings();
  return batch;
}

size_t Client::PendingCount() const {
  std::scoped_lock const lock(impl_->m);
  if (impl_->save != Impl::Save::kBound) return 0;
  return impl_->tracker.Pending();
}

bool Client::MarkApplied(int64_t index) {
  std::scoped_lock const lock(impl_->m);
  if (impl_->save != Impl::Save::kBound) return false;
  return impl_->tracker.MarkApplied(index);
}

bool Client::MarkHeld(int64_t index, HoldKind kind, std::string reason) {
  std::scoped_lock const lock(impl_->m);
  if (impl_->save != Impl::Save::kBound) return false;
  return impl_->tracker.MarkHeld(index, kind, std::move(reason));
}

void Client::RetryHeld() try {
  std::scoped_lock const lock(impl_->m);
  auto& i = *impl_;
  try {
    i.tracker.QueueRetries([&i] {
      if (i.before_operation) i.before_operation(Operation::kPrepareFoundRetry);
    });
  } catch (...) {
    i.ReportOperationError("could not queue held Archipelago item retries");
  }
} catch (...) {
  return;  // Taking the client lock can fail before retry preparation.
}

bool Client::MarkFound(int64_t location) {
  std::scoped_lock const lock(impl_->m);
  auto& i = *impl_;
  if (i.save != Impl::Save::kBound) return false;
  return i.tracker.RecordFoundGrant(location, [&i] {
    if (i.before_operation) i.before_operation(Operation::kRecordFoundGrant);
  });
}

bool Client::MarkFoundHeld(int64_t location, HoldKind kind, std::string reason) try {
  std::scoped_lock const lock(impl_->m);
  if (impl_->save != Impl::Save::kBound) return false;
  return impl_->tracker.MarkFoundHeld(location, kind, std::move(reason));
} catch (...) {
  // Taking the client lock can fail.
  return false;
}

std::vector<HeldItem> Client::HeldItems() const {
  std::scoped_lock const lock(impl_->m);
  auto& i = *impl_;
  std::vector<HeldItem> out;
  const auto& items = i.tracker.Ledger().Items();
  bool const known =
      i.save == Impl::Save::kBound && i.tracker.Verify() == ItemTracker::Verdict::kOk;

  for (const auto& h : i.Binding().held) {
    Item item{.index = h.index};
    if (known && std::cmp_less(h.index, items.size())) {
      item = items[static_cast<size_t>(h.index)];
    }
    out.push_back({.item = item, .kind = h.kind, .reason = h.reason});
  }
  out.insert(out.end(), i.Binding().held_found.begin(), i.Binding().held_found.end());
  return out;
}

bool Client::Received(int64_t index) const {
  std::scoped_lock const lock(impl_->m);
  return impl_->Binding().Received(index);
}

std::vector<Item> Client::ReceivedItems() const {
  std::scoped_lock const lock(impl_->m);
  auto& i = *impl_;
  if (i.save != Impl::Save::kBound || i.tracker.Verify() != ItemTracker::Verdict::kOk) return {};
  return i.tracker.Ledger().Items();
}

bool Client::InServerRollback() const {
  std::scoped_lock const lock(impl_->m);
  return impl_->rollback_reported;
}

ResyncPreview Client::PreviewResync() const {
  std::scoped_lock const lock(impl_->m);
  return impl_->Plan().preview;
}

ResyncPreview Client::Resync() {
  std::scoped_lock const lock(impl_->m);
  auto& i = *impl_;
  ResyncPlan plan;
  std::vector<size_t> held_warning_offsets;
  try {
    if (i.before_operation) i.before_operation(Operation::kPrepareResyncPlan);
    plan = i.Plan(&held_warning_offsets);
    if (plan.preview.status != ResyncPreview::Status::kAvailable) return std::move(plan.preview);

    i.tracker.LoadWithFoundRetryHook(std::move(plan.binding), [&i] {
      if (i.before_operation) i.before_operation(Operation::kPrepareResyncFoundRetries);
    });
  } catch (...) {
    i.ReportOperationError("could not prepare Archipelago re-sync item retries; retry Resync");
    ResyncPreview unavailable;
    unavailable.status = ResyncPreview::Status::kUnavailable;
    return unavailable;
  }
  i.rollback_reported = false;
  i.tracker.ReconcileResyncPickupWarnings();
  i.Emit(event::ServerRollbackResolved{true});
  for (size_t k = 0; k < plan.preview.warnings.size(); ++k) {
    if (std::ranges::binary_search(held_warning_offsets, k)) continue;
    i.LogEvent(Level::kWarning, "re-sync: " + plan.preview.warnings[k]);
  }
  i.ForwardItemWarnings();
  i.AnnounceItems();
  return std::move(plan.preview);
}

CheckResult Client::Check(int64_t location, OwnItem own_item) {
  std::scoped_lock const lock(impl_->m);
  auto& i = *impl_;
  if (i.save == Impl::Save::kNone) return CheckResult::kNoSave;

  i.log.AppendCheck(location, text::NowUtc(), i.cfg.mod_version);  // before sending
  i.ForwardLogWarnings();

  if (own_item == OwnItem::kAlreadyGiven) {
    int64_t item = 0;  // unknown: whichever item the server has there
    auto c = i.CacheIsSaves() ? i.locations.Lookup(location) : std::nullopt;
    if (c && !c->own_world) {
      i.LogEvent(Level::kWarning, "location " + std::to_string(location) +
                                      " holds another player's item; the game can't have given "
                                      "it, so it is not recorded as given");
    } else {
      if (c) item = c->item;
      try {
        (void)i.tracker.RecordGameGrant(location, item, [&i] {
          if (i.before_operation) i.before_operation(Operation::kRecordPickupEvidence);
        });
      } catch (...) {
        i.ReportOperationError(
            "could not record the native Archipelago grant; repeat Check with kAlreadyGiven "
            "at the same location before requesting items");
        return CheckResult::kRetryGrantReport;
      }
      i.ForwardItemWarnings();
    }
  }

  if (i.save != Impl::Save::kBound) return CheckResult::kSavedUnbound;
  if (own_item == OwnItem::kDeliver) i.GrantAtPickup(location);
  if (!i.Active() || !i.QueueProgress(std::array{location}, std::nullopt)) {
    return CheckResult::kSavedOffline;
  }
  return CheckResult::kSending;
}

void Client::Goal() {
  std::scoped_lock const lock(impl_->m);
  auto& i = *impl_;
  if (i.save == Impl::Save::kNone) return;
  i.log.AppendGoal(text::NowUtc(), i.cfg.mod_version);
  i.ForwardLogWarnings();
  if (i.Active()) (void)i.QueueProgress({}, kGoal);
}

bool Client::Collected(int64_t location) const {
  std::scoped_lock const lock(impl_->m);
  auto& i = *impl_;
  if (i.save == Impl::Save::kNone) return false;
  return i.log.HasCheck(location) ||
         (i.SessionMatchesSave() && i.server_checked.contains(location));
}

std::vector<int64_t> Client::MissingLocations() const {
  std::scoped_lock const lock(impl_->m);
  auto& i = *impl_;
  std::vector<int64_t> out;
  if (i.save != Impl::Save::kBound) return out;

  bool session = i.SessionMatchesSave();
  auto missing = [&](int64_t id) {
    if (!i.log.HasCheck(id) && !(session && i.server_checked.contains(id))) out.push_back(id);
  };

  if (session) {
    for (auto id : i.slot_locations) missing(id);
  } else if (i.CacheIsSaves()) {
    for (auto id : i.locations.Locations()) missing(id);  // offline: from the last scout
  }
  return out;
}

std::vector<CheckInfo> Client::Checks() const {
  std::scoped_lock const lock(impl_->m);
  auto& i = *impl_;
  std::vector<CheckInfo> out;
  if (i.save == Impl::Save::kNone) return out;

  bool const session = i.SessionMatchesSave();
  for (const auto& e : i.log.Entries()) {
    if (e.kind != LogEntry::Kind::kCheck) continue;
    bool const confirmed =
        i.log.Confirmed(e.location) || (session && i.server_checked.contains(e.location));
    out.push_back({.location = e.location, .time = e.time, .confirmed = confirmed});
  }
  return out;
}

size_t Client::PendingCheckCount() const {
  size_t n = 0;
  for (const auto& c : Checks()) n += c.confirmed ? 0 : 1;
  return n;
}

std::optional<LocationContents> Client::Lookup(int64_t location) const {
  std::scoped_lock const lock(impl_->m);
  return impl_->LookupLocation(location);
}

void Client::HintLocations(std::vector<int64_t> locations) {
  std::scoped_lock const lock(impl_->m);
  impl_->hints_wanted.insert(locations.begin(), locations.end());
}

std::optional<std::string> Client::ItemName(int64_t item, const std::string& game) const {
  return impl_->session->ItemName(item, game.empty() ? impl_->cfg.game : game);
}
std::optional<std::string> Client::LocationName(int64_t location, const std::string& game) const {
  return impl_->session->LocationName(location, game.empty() ? impl_->cfg.game : game);
}
std::string Client::PlayerName(int slot) const { return impl_->session->PlayerName(slot); }
std::string Client::PlayerGame(int slot) const { return impl_->session->PlayerGame(slot); }

void Client::Say(std::string text) { impl_->session->Say(std::move(text)); }
void Client::SetTags(const std::vector<std::string>& tags) { impl_->session->SetTags(tags); }
void Client::Bounce(const std::string& data_json, const std::vector<std::string>& games,
                    const std::vector<int>& slots, const std::vector<std::string>& tags) {
  impl_->session->Bounce(data_json, games, slots, tags);
}
void Client::Get(const std::vector<std::string>& keys, const std::string& extras_json) {
  impl_->session->Get(keys, extras_json);
}
void Client::Set(SetRequest request) { impl_->session->Set(std::move(request)); }
void Client::SetNotify(const std::vector<std::string>& keys) { impl_->session->SetNotify(keys); }

}  // namespace gml::archipelago
