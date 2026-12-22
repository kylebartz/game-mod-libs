// The client: apclientpp (over IXWebSocket, see wswrap/wswrap.hpp) driven from our own I/O
// thread, plus the save binding, check log, item tracker and location cache. See SPEC.md.
//
// Locking: `m` guards everything the game thread can see. The I/O thread owns `ap` and never
// holds `m` while calling into it in a way that can run our handlers (they take `m`); plain
// getters are fine.
#include "gml/archipelago/client.hpp"

// Everything apclientpp includes, first, so the printf redirect below only reaches its code.
#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cinttypes>
#include <climits>  // apclientpp 0.6.6 uses INT_MIN without including it
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <functional>
#include <limits>
#include <list>
#include <map>
#include <memory>
#include <nlohmann/json.hpp>
#include <optional>
#include <set>
#include <string>
#include <tuple>
#include <utility>
#define WSWRAP_SEND_EXCEPTIONS  // as apclient.hpp would, had it included wswrap first
#include <wswrap.hpp>           // before shlobj.h: winsock2.h must come before windows.h
#ifdef _WIN32
#include <shlobj.h>
#include <sys/utime.h>
#else
#include <time.h>
#include <utime.h>
#endif

// apclientpp prints its notes to stdout/stderr; send them to our log instead.
namespace gml::archipelago::detail {
inline std::function<void(std::string)>& ap_log_sink() {
  thread_local std::function<void(std::string)> sink;
  return sink;
}
inline int ap_vlog(const char* format, va_list args) {
  char buf[1024];
  std::vsnprintf(buf, sizeof buf, format, args);
  std::string text = buf;
  while (!text.empty() && (text.back() == '\n' || text.back() == '\r')) text.pop_back();
  if (text.rfind("APClient: ", 0) == 0) text.erase(0, 10);
  if (ap_log_sink()) ap_log_sink()(std::move(text));
  return 0;
}
inline int ap_printf(const char* format, ...) {
  va_list args;
  va_start(args, format);
  ap_vlog(format, args);
  va_end(args);
  return 0;
}
inline int ap_fprintf(std::FILE*, const char* format, ...) {
  va_list args;
  va_start(args, format);
  ap_vlog(format, args);
  va_end(args);
  return 0;
}
}  // namespace gml::archipelago::detail

#define AP_NO_SCHEMA
#define printf ::gml::archipelago::detail::ap_printf
#define fprintf ::gml::archipelago::detail::ap_fprintf
#include <apclient.hpp>
#undef printf
#undef fprintf

#include <condition_variable>
#include <deque>
#include <mutex>
#include <random>
#include <thread>
#include <unordered_map>

#include "text.hpp"

namespace gml::archipelago {
namespace {

using json = nlohmann::json;
using Level = event::Log::Level;
constexpr int kItemsHandling = 0b111;

std::string default_ca_file() {
#ifdef _WIN32
  return "SYSTEM";  // the Windows root store
#else
  for (const char* env : {"SSL_CERT_FILE", "NIX_SSL_CERT_FILE"}) {
    if (const char* v = std::getenv(env); v && *v) return v;
  }
  for (const char* path : {"/etc/ssl/certs/ca-certificates.crt", "/etc/pki/tls/certs/ca-bundle.crt",
                           "/etc/ssl/cert.pem"}) {
    std::error_code ec;
    if (std::filesystem::exists(path, ec)) return path;
  }
  return "SYSTEM";  // fails with a clear error from IXWebSocket
#endif
}

std::string random_hex(int n) {
  std::random_device rd;
  std::string out;
  for (int i = 0; i < n; ++i) out += "0123456789abcdef"[rd() % 16];
  return out;
}

double unix_now() {
  using namespace std::chrono;
  return duration<double>(system_clock::now().time_since_epoch()).count();
}

}  // namespace

struct Client::Impl {
  explicit Impl(Config c) : cfg(std::move(c)) {
    if (cfg.uuid.empty()) cfg.uuid = random_hex(32);
    if (cfg.ca_file.empty()) cfg.ca_file = default_ca_file();
    if (cfg.cache_dir.empty()) cfg.cache_dir = cfg.check_log_dir;
    server = cfg.server;
    slot_name = cfg.slot_name;
    password = cfg.password;
    io = std::thread([this] { run(); });
  }

  ~Impl() {
    {
      std::lock_guard lock(m);
      stopping = true;
    }
    cv.notify_all();
    io.join();
  }

  // --- shared with the game thread (under m) ---
  Config cfg;
  mutable std::mutex m;
  std::condition_variable cv;
  bool stopping = false;
  bool woken = false;
  std::deque<std::function<void()>> commands;
  std::vector<Event> events;
  ConnectionState state = ConnectionState::Disconnected;

  enum class Save { None, Unbound, Proposed, Bound } save = Save::None;
  ItemTracker tracker;  // the loaded save's binding, and the session's item list
  CheckLog log;         // the loaded save's: its slot's log, or its own while unbound
  LocationCache locations;
  std::string locations_seed;
  int locations_slot = -1;
  ItemLedger session_items;   // the connected slot's list; the tracker's copy only if it is the
                              // save's slot (else the save's cached list)
  ItemListCache items_cache;  // the session's list on disk (append-only)
  std::pair<uint64_t, size_t> items_cached{~0ull, 0};  // the list items_cache was updated with

  // The current (or last) slot session, and what it learned.
  bool slot_connected = false;
  bool frame_dirty = false;  // re-check items once apclientpp has handled the whole frame
  std::string room_seed;
  std::string session_seed;
  int session_slot = -1;
  std::string session_slot_name;
  std::set<int64_t> slot_locations;  // missing ∪ checked, from Connected
  std::set<int64_t> server_checked;
  bool scouted_session = false;
  std::set<std::pair<std::string, int>> declined;  // binds the player declined this run
  bool mismatch_reported = false;
  bool rollback_reported = false;  // event::ServerRollback emitted, not resolved yet
  // Re-sync readiness. Every resend of the log starts a new round; during a rollback the I/O
  // thread then sends Sync and a Get probe. MultiServer handles a client's packets in order and
  // answers Sync with the whole list as it is after the resent LocationChecks, sent before the
  // probe's Retrieved: so once the probe comes back, the list holds every resent check's item.
  // Check log entries a failed write left in memory are retried this often.
  std::chrono::steady_clock::time_point next_log_retry{};
  uint64_t resend_round = 0;
  uint64_t probed_round = 0;  // the round the last probe was sent for (0: none)
  bool resync_ready = false;
  size_t announced_pending = 0;

  // --- I/O thread only ---
  std::thread io;
  std::unique_ptr<APClient> ap;
  std::string server, slot_name, password;
  bool want_connection = true;
  std::set<double> sent_deaths;
  double print_tokens = -1;  // full on first use
  std::chrono::steady_clock::time_point print_refill = std::chrono::steady_clock::now();
  size_t prints_dropped = 0;

  // ---------------------------------------------------------------- helpers (under m)

  void emit(Event e) { events.push_back(std::move(e)); }
  void log_event(Level level, std::string text) { emit(event::Log{level, std::move(text)}); }
  void forward_log_warnings() {
    for (auto& w : log.take_warnings()) log_event(Level::Warning, std::move(w));
  }
  const SaveBinding& binding() const { return tracker.binding(); }

  // The loaded save is bound to the session's slot: its items and checks belong together.
  bool session_matches_save() const {
    return save == Save::Bound && session_seed == binding().seed && session_slot == binding().slot;
  }
  bool active() const { return slot_connected && session_matches_save(); }

  void post(std::function<void()> f) {
    {
      std::lock_guard lock(m);
      commands.push_back(std::move(f));
    }
    cv.notify_all();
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
      p.preview.reason = "waiting for the server to process the resent checks";
      return p;
    }
    auto old = old_list();
    return plan_resync(binding(), old ? std::span<const Item>(*old) : std::span<const Item>(),
                       tracker.ledger().items());
  }

  // Writes the session's item list to disk when it changed.
  void cache_session_items() {
    if (!session_items.known() || session_slot < 0) return;
    std::pair<uint64_t, size_t> now{session_items.generation(), session_items.items().size()};
    if (now == items_cached) return;
    items_cached = now;
    if (!items_cache.is_open()) items_cache.open(cfg.cache_dir, session_seed, session_slot);
    items_cache.update(session_items.items());
    for (auto& w : items_cache.take_warnings()) log_event(Level::Warning, std::move(w));
  }

  // An own-world item at a checked location is offered at once (see Config).
  bool grant_at_pickup(int64_t location) {
    if (!cfg.grant_own_items_at_pickup || save != Save::Bound) return false;
    if (locations_seed != binding().seed || locations_slot != binding().slot) return false;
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
        if (declined.count({session_seed, session_slot})) return false;
        if (!cfg.confirm_bind) {
          bind();
          return false;
        }
        save = Save::Proposed;
        emit(event::BindProposed{session_seed, session_slot, session_slot_name,
                                 log.checks().size()});
        return false;
      case Save::Bound:
        break;
    }
    if (binding().seed != session_seed) {
      report_mismatch(event::BindingProblem::Kind::SeedMismatch,
                      "This save belongs to multiworld " + binding().seed +
                          ", but the server is hosting " + session_seed +
                          ". Nothing is sent or received for this save.");
      return false;
    }
    if (binding().slot != session_slot) {
      if (session_slot_name != binding().slot_name) return true;  // connect as the save's slot
      report_mismatch(event::BindingProblem::Kind::SlotMismatch,
                      "This save belongs to slot " + std::to_string(binding().slot) + " (" +
                          binding().slot_name + "), but the connection is slot " +
                          std::to_string(session_slot) + ".");
    }
    return false;
  }

  void report_mismatch(event::BindingProblem::Kind kind, std::string message) {
    if (mismatch_reported) return;
    mismatch_reported = true;
    emit(event::BindingProblem{kind, std::move(message)});
  }

  // An unbound save meets its slot: bind it, and merge its own log into the slot's.
  void bind() {
    CheckLog unbound = std::move(log);
    log = CheckLog();
    SaveBinding b = binding();
    b.seed = session_seed;
    b.slot = session_slot;
    b.slot_name = session_slot_name;
    b.applied_count = 0;
    b.held.clear();
    b.fingerprint = 0;
    b.pickups.clear();
    tracker.load(b);
    save = Save::Bound;
    mismatch_reported = rollback_reported = false;
    announced_pending = 0;
    open_log(LogOwner{b.seed, b.slot, b.slot_name, {}});
    size_t merged = unbound.is_open() ? log.merge_from(unbound) : 0;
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
    emit(event::SaveBound{b, merged});
    frame_dirty = true;
  }

  // After a frame (or a save change): offer items, or say why not.
  void announce_items() {
    if (save != Save::Bound) return;
    auto verdict = tracker.verify();
    if (!tracker.ledger().live()) verdict = ItemTracker::Verdict::Unknown;  // a cached list
    if (verdict == ItemTracker::Verdict::Shorter || verdict == ItemTracker::Verdict::Different) {
      if (!rollback_reported) {
        rollback_reported = true;
        cache_session_items();  // keep the old list on disk before looking for it
        emit(event::ServerRollback{
            binding().applied_count, static_cast<int64_t>(tracker.ledger().items().size()),
            old_list().has_value(),
            "The server has lost some progress (probably restored from an older backup). Ask "
            "the host to restore its latest save, then reconnect."});
      }
    } else if (verdict == ItemTracker::Verdict::Ok && rollback_reported) {
      rollback_reported = false;
      emit(event::ServerRollbackResolved{false});
    }
    auto pending = tracker.pending();
    if (pending && pending != announced_pending) emit(event::ItemsAvailable{pending});
    announced_pending = pending;
  }

  // ---------------------------------------------------------------- I/O thread

  void run() {
    wswrap::wakeup_hook() = [this] {
      {
        std::lock_guard lock(m);
        woken = true;
      }
      cv.notify_all();
    };
    wswrap::open_info_hook() = [this](const std::string& extensions) {
      std::lock_guard lock(m);
      log_event(Level::Info, "socket open to " + server +
                                 (extensions.empty() ? ", uncompressed (no permessage-deflate)"
                                                     : ", extensions: " + extensions));
    };
    detail::ap_log_sink() = [this](std::string text) {
      std::lock_guard lock(m);
      log_event(Level::Info, "apclientpp: " + text);
    };
    make_connection();
    for (;;) {
      std::deque<std::function<void()>> todo;
      {
        std::unique_lock lock(m);
        cv.wait_for(lock, std::chrono::milliseconds(20),
                    [this] { return stopping || woken || !commands.empty(); });
        if (stopping) break;
        woken = false;
        todo.swap(commands);
      }
      for (auto& f : todo) f();
      if (ap) ap->poll();
      std::lock_guard lock(m);
      if (frame_dirty) {
        frame_dirty = false;
        announce_items();
        cache_session_items();
      }
      if (log.unwritten() && std::chrono::steady_clock::now() >= next_log_retry) {
        next_log_retry = std::chrono::steady_clock::now() + std::chrono::seconds(1);
        log.retry_writes();
        forward_log_warnings();
      }
      if (rollback_reported && slot_connected && ap && probed_round != resend_round) {
        probed_round = resend_round;
        resync_ready = false;
        // Sends only (no handler runs), so holding m is fine.
        ap->Sync();
        ap->Get({"gml_archipelago_probe"},
                json{{"gml_archipelago_probe", static_cast<int64_t>(probed_round)}});
      }
    }
    ap.reset();
  }

  void make_connection() {
    ap.reset();
    {
      std::lock_guard lock(m);
      slot_connected = false;
      state = ConnectionState::Disconnected;
    }
    if (!want_connection || server.empty()) return;
    try {
      ap = std::make_unique<APClient>(cfg.uuid, cfg.game, server, cfg.ca_file);
    } catch (const std::exception& e) {
      std::lock_guard lock(m);
      log_event(Level::Error, std::string("can't connect: ") + e.what());
      return;
    }
    ap->set_receive_own_locations(true);  // "checked" means the server has it
    ap->set_socket_connected_handler([this] {
      std::lock_guard lock(m);
      state = ConnectionState::Connecting;
    });
    ap->set_socket_error_handler([this](const std::string& error) {
      std::lock_guard lock(m);
      if (!error.empty()) log_event(Level::Info, "connection: " + error);
    });
    ap->set_socket_disconnected_handler([this] { on_disconnected(); });
    ap->set_room_info_handler([this] { on_room_info(); });
    ap->set_slot_refused_handler([this](const std::list<std::string>& errors) {
      std::lock_guard lock(m);
      state = ConnectionState::Refused;
      emit(event::Refused{{errors.begin(), errors.end()}});
    });
    ap->set_slot_connected_handler([this](const json& slot_data) { on_slot_connected(slot_data); });
    ap->set_items_received_handler(
        [this](const std::list<APClient::NetworkItem>& items) { on_items(items); });
    ap->set_location_checked_handler(
        [this](const std::list<int64_t>& locations) { on_checked(locations); });
    ap->set_location_info_handler(
        [this](const std::list<APClient::NetworkItem>& items) { on_scouted(items); });
    ap->set_print_json_handler([this](const APClient::PrintJSONArgs& args) { on_print(args); });
    ap->set_bounced_handler([this](const json& packet) { on_bounced(packet); });
    ap->set_retrieved_handler(
        [this](const std::map<std::string, json>&, const json& message) { on_retrieved(message); });
  }

  void on_retrieved(const json& message) {
    auto probe = message.find("gml_archipelago_probe");
    if (probe == message.end() || !probe->is_number_integer()) return;
    std::lock_guard lock(m);
    if (probe->get<int64_t>() != static_cast<int64_t>(probed_round) ||
        probed_round != resend_round || resync_ready || !rollback_reported) {
      return;  // a stale probe, or nothing to wait for
    }
    resync_ready = true;
    emit(event::ResyncReady{plan().preview.status == ResyncPreview::Status::Available});
  }

  void on_disconnected() {
    std::lock_guard lock(m);
    resync_ready = false;
    probed_round = 0;
    bool was = slot_connected;
    slot_connected = false;
    if (state != ConnectionState::Refused) state = ConnectionState::Disconnected;
    if (was) emit(event::Disconnected{});
  }

  void on_room_info() {
    {
      std::lock_guard lock(m);
      room_seed = ap->get_seed();
    }
    connect_slot();
  }

  // Sends Connect for the loaded save's slot (or the configured one), unless the save belongs
  // to another seed.
  void connect_slot() {
    if (!ap || ap->get_state() < APClient::State::ROOM_INFO) return;
    std::string name;
    {
      std::lock_guard lock(m);
      if (save == Save::Bound && binding().seed != room_seed) {
        report_mismatch(event::BindingProblem::Kind::SeedMismatch,
                        "This save belongs to multiworld " + binding().seed +
                            ", but the server is hosting " + room_seed +
                            ". Nothing is sent or received for this save.");
        return;
      }
      name = save == Save::Bound ? binding().slot_name : slot_name;
    }
    std::list<std::string> tags;
    if (cfg.death_link) tags.push_back("DeathLink");
    APClient::Version version{cfg.client_version[0], cfg.client_version[1], cfg.client_version[2]};
    ap->ConnectSlot(name, password, kItemsHandling, tags, version);
  }

  void on_slot_connected(const json& slot_data) {
    bool reconnect = false;
    {
      std::lock_guard lock(m);
      std::string seed = ap->get_seed();
      int slot = ap->get_player_number();
      if (seed != session_seed || slot != session_slot) {  // another room or slot
        session_items.reset();
        items_cache = ItemListCache();
        items_cached = {~0ull, 0};
        scouted_session = false;
        server_checked.clear();
        mismatch_reported = rollback_reported = false;
        announced_pending = 0;
      }
      session_seed = seed;
      session_slot = slot;
      session_slot_name = ap->get_slot();
      slot_connected = true;
      state = ConnectionState::Connected;
      session_items.on_connected();  // the full list follows in this frame, if it isn't empty
      announced_pending = 0;
      auto checked = ap->get_checked_locations();
      auto missing = ap->get_missing_locations();
      server_checked.insert(checked.begin(), checked.end());
      slot_locations = checked;
      slot_locations.insert(missing.begin(), missing.end());
      load_locations(seed, slot);
      reconnect = evaluate_save();
      if (session_matches_save()) tracker.use_live_list(session_items);
      emit(event::Connected{ap->get_team_number(), slot, slot_data.dump()});
      frame_dirty = true;
    }
    if (reconnect) {
      connect_slot();
      return;
    }
    send_everything();
    scout_once();
  }

  // The whole log and the goal, as on every connect. LocationChecks is idempotent.
  void send_everything() {
    std::list<int64_t> ids;
    bool goal = false;
    {
      std::lock_guard lock(m);
      if (!active()) return;
      ids = valid_ids(log.checks());
      goal = log.has_goal();
      ++resend_round;  // a rollback's re-sync waits for the server to process these
      resync_ready = false;
    }
    if (!ids.empty()) ap->LocationChecks(ids);
    if (goal) ap->StatusUpdate(APClient::ClientStatus::GOAL);
  }

  // Only IDs the slot has; the others are reported and not sent. (under m)
  std::list<int64_t> valid_ids(const std::vector<int64_t>& ids) {
    std::list<int64_t> out;
    for (auto id : ids) {
      if (slot_locations.count(id)) {
        out.push_back(id);
      } else {
        log_event(Level::Warning,
                  "location " + std::to_string(id) + " is not one of this slot's; not sent");
      }
    }
    return out;
  }

  void send_checks(std::vector<int64_t> ids) {
    std::list<int64_t> valid;
    {
      std::lock_guard lock(m);
      if (!active()) return;
      valid = valid_ids(ids);
    }
    if (!valid.empty() && ap) ap->LocationChecks(valid);
  }

  // One LocationScouts for all of the slot's locations, once per session.
  void scout_once() {
    std::list<int64_t> ids;
    {
      std::lock_guard lock(m);
      if (scouted_session || !slot_connected) return;
      scouted_session = true;
      ids.assign(slot_locations.begin(), slot_locations.end());
    }
    if (!ids.empty()) ap->LocationScouts(ids, 0);  // 0: no hints created
  }

  void on_scouted(const std::list<APClient::NetworkItem>& items) {
    std::vector<LocationContents> entries;
    int self = ap->get_player_number();
    for (const auto& i : items) {
      const auto& game = ap->get_player_game(i.player);
      auto name = ap->get_item_name(i.item, game);
      if (name.rfind("Unknown", 0) == 0) name.clear();
      entries.push_back({i.location, i.item, i.player, i.flags, i.player == self, name,
                         ap->get_player_alias(i.player), game});
    }
    std::lock_guard lock(m);
    load_locations(session_seed, session_slot);
    std::string error;
    if (!locations.store(std::move(entries), error)) log_event(Level::Warning, error);
  }

  void on_checked(const std::list<int64_t>& ids) {
    std::lock_guard lock(m);
    server_checked.insert(ids.begin(), ids.end());
    if (!session_matches_save()) return;
    std::vector<int64_t> ours;
    for (auto id : ids) {
      if (log.has_check(id) && !log.confirmed(id)) ours.push_back(id);
    }
    if (ours.empty()) return;
    log.append_confirmed(ours, text::now_utc());
    forward_log_warnings();
    emit(event::ChecksConfirmed{std::move(ours)});
  }

  void on_items(const std::list<APClient::NetworkItem>& received) {
    if (received.empty()) return;
    std::vector<Item> items;
    items.reserve(received.size());
    for (const auto& i : received) {
      items.push_back({i.index, i.item, i.location, i.player, i.flags});
    }
    bool sync = false;
    {
      std::lock_guard lock(m);
      auto index = items.front().index;
      sync = session_items.on_received(index, items) == ItemLedger::Result::NeedSync;
      if (session_matches_save() && tracker.ledger().live()) tracker.on_received(index, items);
      frame_dirty = true;
    }
    if (sync) {
      ap->Sync();
      send_everything();
    }
  }

  // Passes on prints that involve this slot, rate limited.
  void on_print(const APClient::PrintJSONArgs& args) {
    auto text = ap->render_json(args.data, APClient::RenderFormat::TEXT);
    std::lock_guard lock(m);
    bool about_items = args.type == "ItemSend" || args.type == "ItemCheat" || args.type == "Hint";
    bool ours = (args.receiving && *args.receiving == session_slot) ||
                (args.item && args.item->player == session_slot);
    if (about_items && !ours && !cfg.print_others_items) return;

    auto now = std::chrono::steady_clock::now();
    double rate = cfg.prints_per_second > 0 ? cfg.prints_per_second : 1e9;
    if (print_tokens < 0) print_tokens = 2 * rate;
    print_tokens = std::min(
        2 * rate, print_tokens + rate * std::chrono::duration<double>(now - print_refill).count());
    print_refill = now;
    if (print_tokens < 1 && !ours) {
      ++prints_dropped;
      return;
    }
    print_tokens = std::max(0.0, print_tokens - 1);
    if (prints_dropped) {
      emit(event::Print{"(" + std::to_string(prints_dropped) + " more messages not shown)", ""});
      prints_dropped = 0;
    }
    emit(event::Print{std::move(text), args.type});
  }

  void on_bounced(const json& packet) {
    auto tags = packet.find("tags");
    if (tags == packet.end() || !tags->is_array()) return;
    bool death = false;
    for (const auto& t : *tags) {
      death = death || (t.is_string() && t.get<std::string>() == "DeathLink");
    }
    if (!death) return;
    const auto& data = packet.value("data", json::object());
    double time = data.value("time", 0.0);
    if (sent_deaths.count(time)) return;  // our own echo
    std::lock_guard lock(m);
    if (!cfg.death_link) return;
    emit(event::DeathLink{data.value("source", std::string()), data.value("cause", std::string()),
                          time});
  }

  // The game loaded or left a save.
  void on_save_changed() {
    bool reconnect = false;
    {
      std::lock_guard lock(m);
      if (!slot_connected) {
        reconnect = true;  // a seed mismatch may have held the slot connection back
      } else {
        reconnect = evaluate_save();
        if (session_matches_save()) attach_item_list();
        frame_dirty = true;
      }
    }
    if (reconnect) {
      connect_slot();
    } else {
      send_everything();
    }
  }

  void on_bind_answer(bool yes) {
    {
      std::lock_guard lock(m);
      if (save != Save::Proposed || !slot_connected) return;
      if (!yes) {
        declined.insert({session_seed, session_slot});
        save = Save::Unbound;
        return;
      }
      bind();
    }
    send_everything();
  }
};

// ---------------------------------------------------------------- game-facing API

Client::Client(Config config) : impl_(std::make_unique<Impl>(std::move(config))) {}
Client::~Client() = default;

void Client::connect(std::string server, std::string slot_name, std::string password) {
  impl_->post([impl = impl_.get(), server = std::move(server), slot_name = std::move(slot_name),
               password = std::move(password)] {
    if (!server.empty()) impl->server = server;
    if (!slot_name.empty()) impl->slot_name = slot_name;
    if (!password.empty()) impl->password = password;
    {
      std::lock_guard lock(impl->m);
      impl->declined.clear();
    }
    impl->want_connection = true;
    impl->make_connection();
  });
}

void Client::disconnect() {
  impl_->post([impl = impl_.get()] {
    impl->want_connection = false;
    bool was;
    {
      std::lock_guard lock(impl->m);
      was = impl->slot_connected;
    }
    impl->make_connection();
    if (was) {
      std::lock_guard lock(impl->m);
      impl->emit(event::Disconnected{});
    }
  });
}

ConnectionState Client::state() const {
  std::lock_guard lock(impl_->m);
  return impl_->state;
}

void Client::load_save(const SaveBinding& b) {
  {
    std::lock_guard lock(impl_->m);
    auto& i = *impl_;
    SaveBinding binding = b;
    if (binding.save_id.empty()) {
      binding.save_id = SaveBinding::create().save_id;
      i.log_event(Level::Warning, "the save had no save ID; gave it " + binding.save_id +
                                      " (create saves with SaveBinding::create())");
    }
    i.tracker.load(binding);
    i.mismatch_reported = i.rollback_reported = false;
    i.announced_pending = 0;
    if (binding.bound()) {
      i.save = Impl::Save::Bound;
      i.open_log(LogOwner{binding.seed, binding.slot, binding.slot_name, {}});
      i.load_locations(binding.seed, binding.slot);
      i.attach_item_list();
      i.grant_logged_pickups();  // own-world items from logged checks the save doesn't have
      i.announce_items();
    } else {
      i.save = Impl::Save::Unbound;
      i.open_log(LogOwner{{}, -1, {}, binding.save_id});
    }
  }
  impl_->post([impl = impl_.get()] { impl->on_save_changed(); });
}

void Client::unload_save() {
  std::lock_guard lock(impl_->m);
  impl_->save = Impl::Save::None;
  impl_->tracker.load(SaveBinding());
}

SaveBinding Client::binding() const {
  std::lock_guard lock(impl_->m);
  return impl_->binding();
}

void Client::confirm_bind() {
  impl_->post([impl = impl_.get()] { impl->on_bind_answer(true); });
}

void Client::decline_bind() {
  impl_->post([impl = impl_.get()] { impl->on_bind_answer(false); });
}

std::vector<Event> Client::poll() {
  std::lock_guard lock(impl_->m);
  return std::exchange(impl_->events, {});
}

// The tracker only offers server entries from a live list of the save's own slot (see
// attach_item_list); a cached list only backs pickup grants.
ItemBatch Client::pending_items(size_t max) {
  std::lock_guard lock(impl_->m);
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
  std::lock_guard lock(impl_->m);
  if (impl_->save != Impl::Save::Bound) return 0;
  return impl_->tracker.pending();
}

bool Client::mark_applied(int64_t index) {
  std::lock_guard lock(impl_->m);
  if (impl_->save != Impl::Save::Bound) return false;
  return impl_->tracker.mark_applied(index);
}

bool Client::mark_held(int64_t index, HoldKind kind, std::string reason) {
  std::lock_guard lock(impl_->m);
  if (impl_->save != Impl::Save::Bound) return false;
  return impl_->tracker.mark_held(index, kind, std::move(reason));
}

bool Client::server_rollback() const {
  std::lock_guard lock(impl_->m);
  return impl_->rollback_reported;
}

ResyncPreview Client::preview_resync() const {
  std::lock_guard lock(impl_->m);
  return impl_->plan().preview;
}

ResyncPreview Client::resync() {
  std::lock_guard lock(impl_->m);
  auto& i = *impl_;
  auto plan = i.plan();
  if (plan.preview.status != ResyncPreview::Status::Available) return plan.preview;
  i.tracker.load(std::move(plan.binding));  // keeps the session's list; held entries are due
  i.rollback_reported = false;
  i.emit(event::ServerRollbackResolved{true});
  for (const auto& w : plan.preview.warnings) i.log_event(Level::Warning, "re-sync: " + w);
  i.announced_pending = 0;
  i.announce_items();
  return plan.preview;
}

bool Client::mark_found(int64_t location) {
  std::lock_guard lock(impl_->m);
  if (impl_->save != Impl::Save::Bound) return false;
  return impl_->tracker.mark_found(location);
}

void Client::retry_held() {
  std::lock_guard lock(impl_->m);
  impl_->tracker.retry_held();
}

std::vector<HeldItem> Client::held_items() const {
  std::lock_guard lock(impl_->m);
  auto& i = *impl_;
  std::vector<HeldItem> out;
  const auto& items = i.tracker.ledger().items();
  bool known = i.save == Impl::Save::Bound && i.tracker.verify() == ItemTracker::Verdict::Ok;
  for (const auto& h : i.binding().held) {
    Item item{h.index};
    if (known && h.index < static_cast<int64_t>(items.size())) {
      item = items[static_cast<size_t>(h.index)];
    }
    out.push_back({item, h.kind, h.reason});
  }
  return out;
}

bool Client::received(int64_t index) const {
  std::lock_guard lock(impl_->m);
  return impl_->binding().received(index);
}

std::vector<Item> Client::received_items() const {
  std::lock_guard lock(impl_->m);
  auto& i = *impl_;
  if (i.save != Impl::Save::Bound || i.tracker.verify() != ItemTracker::Verdict::Ok) return {};
  return i.tracker.ledger().items();
}

std::optional<LocationContents> Client::lookup(int64_t location) const {
  std::lock_guard lock(impl_->m);
  if (impl_->save != Impl::Save::Bound) return std::nullopt;
  return impl_->locations.lookup(location);
}

CheckResult Client::check(int64_t location) {
  std::lock_guard lock(impl_->m);
  auto& i = *impl_;
  if (i.save == Impl::Save::None) return CheckResult::NoSave;
  i.log.append_check(location, text::now_utc(), i.cfg.mod_version);  // before sending
  i.forward_log_warnings();
  if (i.save != Impl::Save::Bound) return CheckResult::SavedUnbound;
  if (i.grant_at_pickup(location)) i.announce_items();
  if (!i.active()) return CheckResult::SavedOffline;
  i.commands.push_back([impl = impl_.get(), location] { impl->send_checks({location}); });
  i.cv.notify_all();
  return CheckResult::Sending;
}

void Client::goal() {
  std::lock_guard lock(impl_->m);
  auto& i = *impl_;
  if (i.save == Impl::Save::None) return;
  i.log.append_goal(text::now_utc(), i.cfg.mod_version);
  i.forward_log_warnings();
  if (!i.active()) return;
  i.commands.push_back([impl = impl_.get()] {
    if (impl->ap) impl->ap->StatusUpdate(APClient::ClientStatus::GOAL);
  });
  i.cv.notify_all();
}

bool Client::collected(int64_t location) const {
  std::lock_guard lock(impl_->m);
  auto& i = *impl_;
  if (i.save == Impl::Save::None) return false;
  return i.log.has_check(location) ||
         (i.session_matches_save() && i.server_checked.count(location));
}

std::vector<int64_t> Client::missing_locations() const {
  std::lock_guard lock(impl_->m);
  auto& i = *impl_;
  std::vector<int64_t> out;
  if (i.save != Impl::Save::Bound) return out;
  bool session = i.session_matches_save();
  auto missing = [&](int64_t id) {
    if (!i.log.has_check(id) && !(session && i.server_checked.count(id))) out.push_back(id);
  };
  if (session) {
    for (auto id : i.slot_locations) missing(id);
  } else if (i.locations_seed == i.binding().seed && i.locations_slot == i.binding().slot) {
    for (auto id : i.locations.locations()) missing(id);  // offline: from the last scout
  }
  return out;
}

std::vector<CheckInfo> Client::checks() const {
  std::lock_guard lock(impl_->m);
  auto& i = *impl_;
  std::vector<CheckInfo> out;
  if (i.save == Impl::Save::None) return out;
  bool session = i.session_matches_save();
  for (const auto& e : i.log.entries()) {
    if (e.kind != LogEntry::Kind::Check) continue;
    bool confirmed = i.log.confirmed(e.location) || (session && i.server_checked.count(e.location));
    out.push_back({e.location, e.time, confirmed});
  }
  return out;
}

size_t Client::pending_check_count() const {
  size_t n = 0;
  for (const auto& c : checks()) n += c.confirmed ? 0 : 1;
  return n;
}

void Client::say(std::string text) {
  impl_->post([impl = impl_.get(), text = std::move(text)] {
    if (impl->ap) impl->ap->Say(text);
  });
}

void Client::send_death(std::string cause) {
  impl_->post([impl = impl_.get(), cause = std::move(cause)] {
    if (!impl->ap || !impl->cfg.death_link) return;
    double time = unix_now();
    impl->sent_deaths.insert(time);
    json data{{"time", time}, {"cause", cause}, {"source", impl->ap->get_slot()}};
    impl->ap->Bounce(data, {}, {}, {"DeathLink"});
  });
}

}  // namespace gml::archipelago
