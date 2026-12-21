// The client: apclientpp (over IXWebSocket, see wswrap/wswrap.hpp) driven from our own I/O
// thread, plus the save binding, check log and item ledger. See DESIGN.md.
//
// Locking: `m` guards everything the game thread can see. The I/O thread owns `ap` and never
// holds `m` while calling into it, because apclientpp calls our handlers (which take `m`) from
// inside its own functions.
#include "apc/client.hpp"

#include <climits>  // apclientpp 0.6.6 uses INT_MIN without including it

#define AP_NO_SCHEMA
#include <apclient.hpp>

#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <deque>
#include <mutex>
#include <random>
#include <set>
#include <thread>
#include <unordered_map>
#include <utility>

namespace apc {
namespace {

using json = nlohmann::json;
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

std::string random_uuid() {
  std::random_device rd;
  std::string out;
  for (int i = 0; i < 32; ++i) out += "0123456789abcdef"[rd() % 16];
  return out;
}

double unix_now() {
  using namespace std::chrono;
  return duration<double>(system_clock::now().time_since_epoch()).count();
}

}  // namespace

struct Client::Impl {
  explicit Impl(Config c) : cfg(std::move(c)) {
    if (cfg.uuid.empty()) cfg.uuid = random_uuid();
    if (cfg.ca_file.empty()) cfg.ca_file = default_ca_file();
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
  enum class Save { None, Unbound, Bound } save = Save::None;
  SaveBinding binding;
  CheckLog log;
  std::string log_seed;  // whose log is open
  int log_slot = -1;
  std::vector<int64_t> held_checks;  // made by a save that isn't bound yet
  bool held_goal = false;

  // The current (or last) slot session, and what it learned.
  bool slot_connected = false;
  std::string room_seed;
  std::string session_seed;
  int session_slot = -1;
  ItemLedger ledger;
  std::set<int64_t> slot_locations;  // missing ∪ checked, from Connected
  std::set<int64_t> server_checked;
  std::unordered_map<int64_t, Item> scouts;
  bool scouted_session = false;
  bool rollback_reported = false;
  bool mismatch_reported = false;

  // --- I/O thread only ---
  std::thread io;
  std::unique_ptr<APClient> ap;
  std::string server, slot_name, password;
  bool want_connection = true;
  std::set<double> sent_deaths;
  double print_tokens = -1;  // full on first use
  std::chrono::steady_clock::time_point print_refill = std::chrono::steady_clock::now();
  size_t prints_dropped = 0;

  void emit(Event e) { events.push_back(std::move(e)); }  // under m
  void log_event(event::Log::Level level, std::string text) {
    emit(event::Log{level, std::move(text)});
  }
  void forward_log_warnings() {  // under m
    for (auto& w : log.take_warnings()) log_event(event::Log::Level::Warning, std::move(w));
  }

  // The loaded save and the slot session are the same slot: checks may be sent, items offered.
  bool session_matches_save() const {
    return save == Save::Bound && session_seed == binding.seed && session_slot == binding.slot;
  }
  bool active() const { return slot_connected && session_matches_save(); }

  void post(std::function<void()> f) {
    {
      std::lock_guard lock(m);
      commands.push_back(std::move(f));
    }
    cv.notify_all();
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
      log_event(event::Log::Level::Info,
                "socket open to " + server +
                    (extensions.empty() ? ", uncompressed (no permessage-deflate)"
                                        : ", extensions: " + extensions));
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
      log_event(event::Log::Level::Error, std::string("can't connect: ") + e.what());
      return;
    }
    ap->set_receive_own_locations(true);  // "checked" means the server has it
    ap->set_socket_connected_handler([this] {
      std::lock_guard lock(m);
      state = ConnectionState::Connecting;
    });
    ap->set_socket_error_handler([this](const std::string& error) {
      std::lock_guard lock(m);
      if (!error.empty()) log_event(event::Log::Level::Info, "connection: " + error);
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
    ap->set_location_checked_handler([this](const std::list<int64_t>& locations) {
      std::lock_guard lock(m);
      std::vector<int64_t> confirmed;
      for (auto id : locations) {
        server_checked.insert(id);
        if (session_matches_save() && log.has_check(id)) confirmed.push_back(id);
      }
      if (!confirmed.empty()) emit(event::ChecksConfirmed{std::move(confirmed)});
    });
    ap->set_location_info_handler([this](const std::list<APClient::NetworkItem>& items) {
      std::lock_guard lock(m);
      for (const auto& i : items) {
        scouts[i.location] = Item{-1, i.item, i.location, i.player, i.flags};
      }
    });
    ap->set_print_json_handler([this](const APClient::PrintJSONArgs& args) { on_print(args); });
    ap->set_bounced_handler([this](const json& packet) { on_bounced(packet); });
  }

  void on_disconnected() {
    std::lock_guard lock(m);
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
      if (save == Save::Bound && binding.seed != room_seed) {
        report_mismatch(event::BindingProblem::Kind::SeedMismatch,
                        "This save belongs to multiworld " + binding.seed +
                            ", but the server is hosting " + room_seed +
                            ". Nothing is sent or received for this save.");
        return;
      }
      name = save == Save::Bound ? binding.slot_name : slot_name;
    }
    std::list<std::string> tags;
    if (cfg.death_link) tags.push_back("DeathLink");
    APClient::Version version{cfg.client_version[0], cfg.client_version[1], cfg.client_version[2]};
    ap->ConnectSlot(name, password, kItemsHandling, tags, version);
  }

  void report_mismatch(event::BindingProblem::Kind kind, std::string message) {  // under m
    if (mismatch_reported) return;
    mismatch_reported = true;
    emit(event::BindingProblem{kind, std::move(message)});
  }

  void on_slot_connected(const json& slot_data) {
    {
      std::lock_guard lock(m);
      std::string seed = ap->get_seed();
      int slot = ap->get_player_number();
      if (seed != session_seed || slot != session_slot) {  // another room or slot
        ledger.reset();
        scouts.clear();
        scouted_session = false;
        server_checked.clear();
        rollback_reported = false;
      }
      session_seed = seed;
      session_slot = slot;
      slot_connected = true;
      state = ConnectionState::Connected;
      ledger.on_connected();  // the full list follows in this frame, if it isn't empty
      auto checked = ap->get_checked_locations();
      auto missing = ap->get_missing_locations();
      server_checked.insert(checked.begin(), checked.end());
      slot_locations = checked;
      slot_locations.insert(missing.begin(), missing.end());

      if (save == Save::Unbound) bind_new_save();
      if (save == Save::Bound && binding.seed == seed && binding.slot != slot) {
        report_mismatch(event::BindingProblem::Kind::SlotMismatch,
                        "This save belongs to slot " + std::to_string(binding.slot) + " (" +
                            binding.slot_name + "), but the connection is slot " +
                            std::to_string(slot) + ".");
      }
      emit(event::Connected{ap->get_team_number(), slot, slot_data.dump()});
    }
    send_everything();
    scout_once();
  }

  // A new save meets its slot: bind it, and move the checks it made meanwhile into the log.
  void bind_new_save() {  // under m
    binding = SaveBinding{session_seed, session_slot, ap->get_slot(), 0};
    save = Save::Bound;
    open_log();
    for (auto id : held_checks) log.append_check(id, CheckLog::now_utc(), cfg.mod_version);
    if (held_goal) log.append_goal(CheckLog::now_utc(), cfg.mod_version);
    held_checks.clear();
    held_goal = false;
    forward_log_warnings();
    emit(event::SaveBound{binding});
  }

  void open_log() {  // under m
    if (!cfg.check_log_path) {
      log_event(event::Log::Level::Error, "Config::check_log_path is not set; checks aren't saved");
      log = CheckLog();
      return;
    }
    log_seed = binding.seed;
    log_slot = binding.slot;
    auto path = cfg.check_log_path(binding.seed, binding.slot);
    auto result = log.open(path, LogBinding{binding.seed, binding.slot, binding.slot_name});
    forward_log_warnings();
    if (result == CheckLog::OpenResult::Unreadable || result == CheckLog::OpenResult::Failed) {
      log_event(event::Log::Level::Error,
                log.error() +
                    ". Checks are kept in memory and sent, but not saved until it is "
                    "fixed.");
    }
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
    }
    if (!ids.empty()) ap->LocationChecks(ids);
    if (goal) ap->StatusUpdate(APClient::ClientStatus::GOAL);
  }

  // Only IDs the slot has; the others are reported and not sent.
  std::list<int64_t> valid_ids(const std::vector<int64_t>& ids) {  // under m
    std::list<int64_t> out;
    for (auto id : ids) {
      if (slot_locations.count(id)) {
        out.push_back(id);
      } else {
        log_event(event::Log::Level::Warning,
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

  void scout_once() {
    std::list<int64_t> ids;
    {
      std::lock_guard lock(m);
      if (scouted_session || !slot_connected) return;
      scouted_session = true;
      ids.assign(slot_locations.begin(), slot_locations.end());
    }
    if (!ids.empty()) ap->LocationScouts(ids, 0);  // one batch, no hints created
  }

  void on_items(const std::list<APClient::NetworkItem>& received) {
    if (received.empty()) return;
    std::vector<Item> items;
    items.reserve(received.size());
    for (const auto& i : received)
      items.push_back({i.index, i.item, i.location, i.player, i.flags});
    bool sync = false;
    {
      std::lock_guard lock(m);
      sync = ledger.on_received(items.front().index, items) == ItemLedger::Result::NeedSync;
      if (!sync) announce_items();
    }
    if (sync) {
      ap->Sync();
      send_everything();
    }
  }

  void announce_items() {  // under m
    if (!session_matches_save()) return;
    if (ledger.rolled_back(binding.applied_count)) {
      if (!rollback_reported) {
        rollback_reported = true;
        emit(event::BindingProblem{
            event::BindingProblem::Kind::ServerRolledBack,
            "The server has fewer items for this slot (" + std::to_string(ledger.items().size()) +
                ") than this save has applied (" + std::to_string(binding.applied_count) +
                "). It was probably restarted without its save. No items are given until "
                "that is resolved."});
      }
      return;
    }
    auto count = ledger.pending(binding.applied_count).size();
    if (count) emit(event::ItemsAvailable{count});
  }

  // Passes on prints that involve this slot, rate limited.
  void on_print(const APClient::PrintJSONArgs& args) {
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
    emit(event::Print{ap->render_json(args.data, APClient::RenderFormat::TEXT), args.type});
  }

  void on_bounced(const json& packet) {
    auto tags = packet.find("tags");
    if (tags == packet.end() || !tags->is_array()) return;
    bool death = false;
    for (const auto& t : *tags)
      death = death || (t.is_string() && t.get<std::string>() == "DeathLink");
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
        reconnect = true;  // maybe a seed mismatch held the slot connection back
      } else if (save == Save::Unbound) {
        bind_new_save();
      } else if (save == Save::Bound) {
        if (binding.seed != session_seed) {
          report_mismatch(event::BindingProblem::Kind::SeedMismatch,
                          "This save belongs to multiworld " + binding.seed +
                              ", but the server is hosting " + session_seed +
                              ". Nothing is sent or received for this save.");
        } else if (binding.slot != session_slot) {
          reconnect = true;  // Connect again, as the save's slot
        } else {
          announce_items();
        }
      }
    }
    if (reconnect) {
      connect_slot();
    } else {
      send_everything();
    }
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

void Client::load_save(const SaveBinding& binding) {
  {
    std::lock_guard lock(impl_->m);
    auto& i = *impl_;
    i.binding = binding;
    i.held_checks.clear();
    i.held_goal = false;
    i.mismatch_reported = false;
    i.rollback_reported = false;
    bool same_log = i.log.is_open() && binding.bound() && i.log_seed == binding.seed &&
                    i.log_slot == binding.slot;
    if (binding.bound()) {
      i.save = Impl::Save::Bound;
      // The same slot again (an older save, say): keep the open log, which also remembers every
      // check seen this session.
      if (!same_log) i.open_log();
    } else {
      i.binding.applied_count = 0;
      i.save = Impl::Save::Unbound;
      i.log = CheckLog();
    }
    i.ledger.mark_catch_up();
  }
  impl_->post([impl = impl_.get()] { impl->on_save_changed(); });
}

void Client::unload_save() {
  std::lock_guard lock(impl_->m);
  impl_->save = Impl::Save::None;
  impl_->binding = SaveBinding();
  impl_->held_checks.clear();
  impl_->held_goal = false;
}

SaveBinding Client::binding() const {
  std::lock_guard lock(impl_->m);
  return impl_->binding;
}

std::vector<Event> Client::poll() {
  std::lock_guard lock(impl_->m);
  return std::exchange(impl_->events, {});
}

ItemBatch Client::pending_items(size_t max) const {
  std::lock_guard lock(impl_->m);
  if (!impl_->session_matches_save()) return {};
  return impl_->ledger.take(impl_->binding.applied_count, max);
}

bool Client::mark_applied(size_t count) {
  std::lock_guard lock(impl_->m);
  if (!impl_->session_matches_save()) return count == 0;
  if (impl_->ledger.pending(impl_->binding.applied_count).size() < count) return false;
  impl_->binding.applied_count += static_cast<int64_t>(count);
  return true;
}

std::vector<Item> Client::received_items() const {
  std::lock_guard lock(impl_->m);
  if (!impl_->session_matches_save()) return {};
  return impl_->ledger.items();
}

void Client::report_overflow(const Item& item, const std::string& what) {
  std::lock_guard lock(impl_->m);
  impl_->log_event(event::Log::Level::Warning, "item " + std::to_string(item.item) + " (entry " +
                                                   std::to_string(item.index) +
                                                   ") could not be applied as is: " + what);
}

std::optional<Item> Client::scouted(int64_t location) const {
  std::lock_guard lock(impl_->m);
  auto it = impl_->scouts.find(location);
  if (it == impl_->scouts.end()) return std::nullopt;
  return it->second;
}

CheckResult Client::check(int64_t location) {
  std::lock_guard lock(impl_->m);
  auto& i = *impl_;
  switch (i.save) {
    case Impl::Save::None:
      return CheckResult::NoSave;
    case Impl::Save::Unbound:
      for (auto id : i.held_checks) {
        if (id == location) return CheckResult::Held;
      }
      i.held_checks.push_back(location);
      return CheckResult::Held;
    case Impl::Save::Bound:
      break;
  }
  i.log.append_check(location, CheckLog::now_utc(), i.cfg.mod_version);  // before sending
  i.forward_log_warnings();
  if (!i.active()) return CheckResult::SavedOffline;
  i.commands.push_back([impl = impl_.get(), location] { impl->send_checks({location}); });
  i.cv.notify_all();
  return CheckResult::Sending;
}

void Client::goal() {
  std::lock_guard lock(impl_->m);
  auto& i = *impl_;
  if (i.save == Impl::Save::Unbound) i.held_goal = true;
  if (i.save != Impl::Save::Bound) return;
  i.log.append_goal(CheckLog::now_utc(), i.cfg.mod_version);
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
  if (i.save == Impl::Save::Bound && i.log.has_check(location)) return true;
  for (auto id : i.held_checks) {
    if (id == location) return true;
  }
  return i.session_matches_save() && i.server_checked.count(location);
}

std::vector<int64_t> Client::missing_locations() const {
  std::lock_guard lock(impl_->m);
  auto& i = *impl_;
  std::vector<int64_t> out;
  if (!i.session_matches_save()) return out;
  for (auto id : i.slot_locations) {
    if (!i.server_checked.count(id) && !i.log.has_check(id)) out.push_back(id);
  }
  return out;
}

std::vector<CheckInfo> Client::checks() const {
  std::lock_guard lock(impl_->m);
  auto& i = *impl_;
  std::vector<CheckInfo> out;
  bool session = i.session_matches_save();
  for (const auto& e : i.log.entries()) {
    if (i.save != Impl::Save::Bound) break;
    if (e.kind != LogEntry::Kind::Check) continue;
    out.push_back({e.location, e.time, session && i.server_checked.count(e.location) != 0});
  }
  for (auto id : i.held_checks) out.push_back({id, {}, false});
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

}  // namespace apc
