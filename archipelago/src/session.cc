// Copyright 2026 Kyle Bartz
// SPDX-License-Identifier: MIT

// The session: apclientpp (over IXWebSocket, see wswrap/wswrap.hpp) driven from our own I/O
// thread. Packets become events; sends are queued for the I/O thread. See SPEC.md.
//
// Locking: `m` guards what the game thread can see (the event queue, commands, state, names).
// Only the I/O thread touches `ap`. Hooks and handlers run on the I/O thread without `m`.
#include "gml/archipelago/session.h"

// The standard library, with everything apclientpp includes, first, so the printf redirect below
// only reaches apclientpp's code.
#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cinttypes>
#include <climits>  // apclientpp 0.6.6 uses INT_MIN without including it
#include <condition_variable>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <deque>
#include <exception>
#include <filesystem>
#include <fstream>
#include <functional>
#include <initializer_list>
#include <limits>
#include <list>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <random>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <tuple>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <vector>

#include "ixwebsocket/IXNetSystem.h"
#include "nlohmann/json.hpp"
#include "nlohmann/json_fwd.hpp"

#include "gml/archipelago/items.h"
#define WSWRAP_SEND_EXCEPTIONS  // as apclient.hpp would, had it included wswrap first
// Before shlobj.h: winsock2.h must come before windows.h.
#include "wswrap.hpp"  // NOLINT(build/include_subdir) -- apclientpp includes it as <wswrap.hpp>
#ifdef _WIN32
#include <shlobj.h>

#include <sys/utime.h>
#else
#include <time.h>
#include <utime.h>
#endif

// apclientpp prints its notes to stdout/stderr; send them to our log instead.
namespace gml::archipelago::detail {
// Where apclientpp's notes go: per thread, set by the session's I/O thread.
class ApLog {
 public:
  virtual void Note(std::string text) = 0;

  virtual ~ApLog() = default;

 protected:
  ApLog() = default;
  ApLog(const ApLog&) = default;
  ApLog& operator=(const ApLog&) = default;
  ApLog(ApLog&&) = default;
  ApLog& operator=(ApLog&&) = default;
};

namespace {
ApLog*& CurrentApLog() {
  // NOLINTNEXTLINE(misc-const-correctness) -- set through the reference this returns
  thread_local ApLog* log = nullptr;
  return log;
}
#if defined(__clang__) || defined(__GNUC__)
// NOLINTNEXTLINE(cppcoreguidelines-macro-usage) -- the attribute is clang's and GCC's only
#define GML_AP_PRINTF(fmt, first) __attribute__((format(printf, fmt, first)))
#else
#define GML_AP_PRINTF(fmt, first)
#endif
GML_AP_PRINTF(1, 0) int ApVlog(const char* format, va_list args) {
  std::array<char, 1024> buf{};
  std::vsnprintf(buf.data(), buf.size(), format, args);
  std::string text = buf.data();
  while (!text.empty() && (text.back() == '\n' || text.back() == '\r')) text.pop_back();
  if (text.starts_with("APClient: ")) text.erase(0, 10);
  if (CurrentApLog() != nullptr) CurrentApLog()->Note(std::move(text));
  return 0;
}
// apclientpp's printf and fprintf, which it calls with a format and its arguments.
GML_AP_PRINTF(1, 2) int ApPrintf(const char* format, ...) {
  va_list args{};  // NOLINT(cppcoreguidelines-pro-type-vararg) -- what printf was passed
  va_start(args, format);
  ApVlog(format, args);
  va_end(args);
  return 0;
}
GML_AP_PRINTF(2, 3) int ApFprintf(std::FILE* /*unused*/, const char* format, ...) {
  va_list args{};  // NOLINT(cppcoreguidelines-pro-type-vararg) -- what printf was passed
  va_start(args, format);
  ApVlog(format, args);
  va_end(args);
  return 0;
}
}  // namespace
}  // namespace gml::archipelago::detail

#define AP_NO_SCHEMA
#define AP_NO_DEFAULT_DATA_PACKAGE_STORE  // ours writes to SessionConfig::data_package_dir
// NOLINTNEXTLINE(readability-identifier-naming) -- the redirect takes the name it replaces
#define printf ::gml::archipelago::detail::ApPrintf
// NOLINTNEXTLINE(readability-identifier-naming) -- the redirect takes the name it replaces
#define fprintf ::gml::archipelago::detail::ApFprintf
#include "apclient.hpp"  // NOLINT(build/include_subdir) -- apclientpp's own name, at its root
#undef printf
#undef fprintf

#include "gml/archipelago/net_system.h"
#include "gml/archipelago/text.h"

namespace gml::archipelago {
namespace {

// The users of IXWebSocket's network state (net_system.h). Set up and released under the lock, so
// a user that arrives while the last one releases it waits, then sets it up again. Constant
// initialised and trivially destructible, so it needs no heap and runs no code at load or exit.
struct NetSystemUsers {
  std::mutex mutex;
  int count = 0;  // guarded by mutex
};
static_assert(std::is_trivially_destructible_v<NetSystemUsers>);

NetSystemUsers& Users() {
  static constinit NetSystemUsers users;
  return users;
}

}  // namespace

NetSystemUse::NetSystemUse() {
  auto& users = Users();
  std::scoped_lock const lock(users.mutex);
  // A failed setup (WSAStartup on Windows) isn't counted, so nothing calls the cleanup it would
  // need; the owner's socket then fails as it would have, and the next user tries again.
  if (users.count == 0 && !ix::initNetSystem()) return;
  ++users.count;
  counted_ = true;
}

NetSystemUse::~NetSystemUse() {
  if (!counted_) return;

  auto& users = Users();
  std::scoped_lock const lock(users.mutex);
  if (--users.count == 0) ix::uninitNetSystem();
}

namespace {

using json = nlohmann::json;
using Level = event::Log::Level;

std::string DefaultCaFile() {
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

std::string RandomHex(int n) {
  std::random_device rd;
  std::string out;
  constexpr std::string_view kDigits = "0123456789abcdef";
  for (int i = 0; i < n; ++i) out += kDigits[rd() % kDigits.size()];
  return out;
}

template <typename T>
std::list<T> ToList(const std::vector<T>& v) {
  return {v.begin(), v.end()};
}

json ParseOr(const std::string& text, const json& fallback) {
  auto j = json::parse(text, nullptr, false);
  return j.is_discarded() ? fallback : j;
}

const json& Field(const json& j, const char* key) {
  static const json* const kNone = new json;  // never destroyed, as Google's guide has it
  if (!j.is_object()) return *kNone;

  auto it = j.find(key);
  return it == j.end() ? *kNone : *it;
}

// The first of `keys` an object lacks; nullptr if it has them all or isn't an object.
const char* MissingKey(const json& j, std::initializer_list<const char*> keys) {
  if (!j.is_object()) return nullptr;

  for (const char* key : keys) {
    if (!j.contains(key)) return key;
  }
  return nullptr;
}

std::string UnsafeFieldIn(const json& command) {
  const auto& cmd = Field(command, "cmd");
  if (cmd == "ReceivedItems" || cmd == "LocationInfo") {
    for (const auto& entry : Field(command, cmd == "ReceivedItems" ? "items" : "locations")) {
      if (const char* key = MissingKey(entry, {"item", "location", "player"})) {
        return cmd.get<std::string>() + " entry without \"" + key + "\"";
      }
    }
  } else if (cmd == "DataPackage") {
    for (const auto& [game, package] : Field(Field(command, "data"), "games").items()) {
      if (const char* key = MissingKey(package, {"item_name_to_id", "location_name_to_id"})) {
        return "DataPackage game \"" + game + "\" without \"" + key + "\"";
      }
    }
  }
  return {};
}

// apclientpp reads these fields through a const json's operator[], and a missing key there is
// undefined behaviour (a heap overflow under AddressSanitizer), not an error it can report:
// ReceivedItems and LocationInfo entries need item, location and player, DataPackage games
// item_name_to_id and location_name_to_id. Says which one a message lacks, or nothing; whatever
// else is wrong with it, apclientpp reports.
std::string UnsafeField(const std::string& message) {
  if (message.find("ReceivedItems") == std::string::npos &&
      message.find("LocationInfo") == std::string::npos &&
      message.find("DataPackage") == std::string::npos) {
    return {};
  }

  auto packet = json::parse(message, nullptr, false);
  if (!packet.is_array()) return {};

  for (const auto& command : packet) {
    if (auto what = UnsafeFieldIn(command); !what.empty()) return what;
  }
  return {};
}

}  // namespace

struct Session::Impl final : wswrap::Observer, detail::ApLog {
  // What the sockets and apclientpp tell the I/O thread (wswrap::Observer, detail::ApLog).
  void Wakeup() override {
    {
      std::scoped_lock const lock(m);
      woken = true;
    }
    cv.notify_all();
  }
  void Opened(const std::string& extensions) override {
    Log(Level::kInfo, "socket open to " + server +
                          (extensions.empty() ? ", uncompressed (no permessage-deflate)"
                                              : ", extensions: " + extensions));
  }
  bool Accept(const std::string& message) override {
    auto what = UnsafeField(message);
    if (what.empty()) return true;

    Log(Level::kWarning, "dropped a server message apclientpp can't read safely: " + what);
    return false;
  }
  void Note(std::string text) override { Log(Level::kInfo, "apclientpp: " + text); }

  Impl(SessionConfig c, Hooks h) : cfg(std::move(c)), hooks(std::move(h)), store(this) {
    if (cfg.uuid.empty()) cfg.uuid = RandomHex(32);
    if (cfg.ca_file.empty()) cfg.ca_file = DefaultCaFile();
    PreloadOwnPackage();
    io = std::thread([this] { Run(); });
  }
  Impl(const Impl&) = delete;
  Impl& operator=(const Impl&) = delete;

  ~Impl() override {
    {
      std::scoped_lock const lock(m);
      stopping = true;
    }
    cv.notify_all();
    io.join();
  }

  // --- shared with the game thread (under m) ---
  SessionConfig cfg;
  Hooks hooks;
  mutable std::mutex m;
  std::condition_variable cv;
  bool stopping = false;
  bool woken = false;
  std::deque<std::function<void()>> commands;
  std::vector<SessionEvent> queue;
  ConnectionState state = ConnectionState::kDisconnected;
  uint64_t connection_id = 0;  // set by the I/O thread on each successful slot handshake
  std::optional<uint64_t> dispatch_failure;
  uint64_t requested_connection = 0;  // advanced synchronously by Connect() and Disconnect()
  uint64_t active_request = 0;        // request currently processed by the I/O thread
  bool want_connection = false;       // stays true through drops and automatic reconnects
  struct Names {
    std::unordered_map<int64_t, std::string> items, locations;
  };
  std::map<std::string, Names> names;                          // by game
  std::map<int, std::pair<std::string, std::string>> players;  // slot -> alias, game
  std::vector<std::string> tags;

  // --- I/O thread only ---
  std::thread io;
  std::unique_ptr<APClient> ap;
  std::string server, slot_name, password;
  bool slot_connected = false;
  // At most one live slot can be torn down between polls of ap. Commands run before
  // the next poll, which is the only way a replacement slot can become connected.
  std::optional<size_t> lost_disconnect_at;
  std::vector<SessionEvent> frame;         // events of the packets being handled
  std::vector<std::string> package_games;  // packages loaded or fetched while handling them

  // Data packages on disk: datapackage-<game>.json, the server's JSON for that game.
  struct Store final : APDataPackageStore {
    explicit Store(Impl* i) : impl(i) {}
    Impl* impl;
    // NOLINTNEXTLINE(bugprone-easily-swappable-parameters) -- apclientpp's signature
    bool load(const std::string& game, const std::string& checksum, json& data) override {
      auto j = impl->ReadPackage(game);
      bool const ok = j && (checksum.empty() || j->value("checksum", std::string()) == checksum);
      if (!ok) {
        impl->ForgetNames(game);  // a stale package's names would be wrong
        return false;
      }

      data = std::move(*j);
      impl->LearnNames(game, data);
      return true;
    }
    bool save(const std::string& game, const json& data) override {
      impl->LearnNames(game, data);

      if (impl->cfg.data_package_dir.empty()) return true;

      std::error_code ec;
      std::filesystem::create_directories(impl->cfg.data_package_dir, ec);
      std::string error;
      if (!text::ReplaceFileContents(impl->PackagePath(game), data.dump(), error)) {
        impl->Log(Level::kWarning, error);
        return false;
      }
      return true;
    }
  } store;

  std::filesystem::path PackagePath(const std::string& game) const {
    return cfg.data_package_dir / ("datapackage-" + text::FileSafe(game) + ".json");
  }
  std::optional<json> ReadPackage(const std::string& game) const {
    if (cfg.data_package_dir.empty()) return std::nullopt;
    auto content = text::ReadFile(PackagePath(game));
    if (!content) return std::nullopt;
    auto j = json::parse(*content, nullptr, false);
    if (j.is_discarded() || !j.is_object()) return std::nullopt;
    if (MissingKey(j, {"item_name_to_id", "location_name_to_id"}) != nullptr) return std::nullopt;
    return j;
  }
  void LearnNames(const std::string& game, const json& data) {
    Names n;
    for (auto [key, to] :
         {std::pair{"item_name_to_id", &n.items}, std::pair{"location_name_to_id", &n.locations}}) {
      auto it = data.find(key);
      if (it == data.end() || !it->is_object()) continue;
      for (const auto& [name, id] : it->items()) {
        if (id.is_number_integer()) (*to)[id.get<int64_t>()] = name;
      }
    }

    {
      std::scoped_lock const lock(m);
      names[game] = std::move(n);
    }
    package_games.push_back(game);
  }
  void ForgetNames(const std::string& game) {
    std::scoped_lock const lock(m);
    names.erase(game);
  }
  // Offline, the own game's names come from the last package on disk (checked against the
  // room's checksum once connected).
  void PreloadOwnPackage() {
    if (auto j = ReadPackage(cfg.game)) {
      LearnNames(cfg.game, *j);
      package_games.clear();
    }
  }

  void Log(Level level, std::string text) {
    frame.emplace_back(event::Log{.level = level, .text = std::move(text)});
  }

  void Post(std::function<void()> f) {
    {
      std::scoped_lock const lock(m);
      commands.push_back(std::move(f));
    }
    cv.notify_all();
  }

  void PostConnection(std::function<void(uint64_t)> f) {
    {
      std::scoped_lock const lock(m);
      const auto request = requested_connection + 1;
      commands.emplace_back([f = std::move(f), request] { f(request); });
      requested_connection = request;
    }
    cv.notify_all();
  }

  // Hands the frame's events to the hook, and queues what it keeps.
  void Flush() {
    if (!package_games.empty()) {
      frame.emplace_back(event::DataPackage{std::exchange(package_games, {})});
    }

    auto events = std::exchange(frame, {});
    std::vector<SessionEvent> keep;
    // Even if the frame could not grow, deliver teardown to the client in order.
    // Its pending confirmations still belong to the old slot, before any replacement.
    const auto lost = std::exchange(lost_disconnect_at, std::nullopt);
    for (size_t i = 0; i <= events.size(); ++i) {
      if (lost == i && hooks.event) {
        SessionEvent disconnect = event::Disconnected{};
        static_cast<void>(hooks.event(disconnect));
      }
      if (i == events.size()) break;
      auto& e = events.at(i);
      if (!hooks.event || hooks.event(e)) keep.push_back(std::move(e));
    }

    if (keep.empty()) return;
    std::scoped_lock const lock(m);
    for (auto& e : keep) queue.push_back(std::move(e));
  }

  // ---------------------------------------------------------------- I/O thread

  void Run() {
    wswrap::CurrentObserver() = this;
    detail::CurrentApLog() = this;

    Flush();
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

      for (auto& f : todo) RunCommand(f);
      if (ap) ap->poll();
      Flush();
      if (hooks.tick) hooks.tick();
      Flush();
    }

    ap = nullptr;
  }

  // apclientpp's sends throw when the socket is already closed (WSWRAP_SEND_EXCEPTIONS), which
  // happens when a command runs after the server dropped the connection but before Poll() has
  // seen the close. The packet is lost like any packet on a dying connection; the close follows,
  // and the next connection resends what matters (the check log, the goal).
  void RunCommand(const std::function<void()>& f) {
    try {
      f();
    } catch (const std::exception& e) {
      Log(Level::kInfo, std::string("not sent, the connection is closing: ") + e.what());
    }
  }

  void SetState(ConnectionState s) {
    std::scoped_lock const lock(m);
    state = s;
  }

  // The frame can fail to allocate after teardown. Never lose a replacement request
  // to that notification, even if there is no storage for the diagnostic either.
  void ReportDisconnect() noexcept {
    try {
      if (hooks.before_disconnect_event) hooks.before_disconnect_event();
      frame.emplace_back(event::Disconnected{});
    } catch (...) {
      lost_disconnect_at = frame.size();
      try {
        Log(Level::kError, "could not queue the disconnect event");
      } catch (...) {
        return;
      }
    }
  }

  void MakeConnection(uint64_t request, bool connect) {
    // Publish a completed disconnect only after the old socket has been torn down. Until
    // then active_request differs from requested_connection, even between retry attempts.
    ap = nullptr;
    const bool notify = std::exchange(slot_connected, false);
    {
      std::scoped_lock const lock(m);
      active_request = request;
      want_connection = connect;
      state = ConnectionState::kDisconnected;
    }
    if (notify) ReportDisconnect();
    if (!connect || server.empty()) return;

    try {
      ap = std::make_unique<APClient>(cfg.uuid, cfg.game, server, cfg.ca_file, &store,
                                      false);  // data packages only when asked for
    } catch (const std::exception& e) {
      Log(Level::kError, std::string("can't connect: ") + e.what());
      return;
    }

    ap->set_receive_own_locations(true);  // "checked" means the server has it
    ap->set_socket_connected_handler([this] { SetState(ConnectionState::kConnecting); });
    ap->set_socket_error_handler([this](const std::string& error) {
      if (!error.empty()) Log(Level::kInfo, "connection: " + error);
    });
    ap->set_socket_disconnected_handler([this] {
      bool const was = std::exchange(slot_connected, false);
      {
        std::scoped_lock const lock(m);
        if (state != ConnectionState::kRefused) state = ConnectionState::kDisconnected;
      }
      if (was) frame.emplace_back(event::Disconnected{});
    });

    ap->set_room_info_handler([this] {
      frame.emplace_back(
          event::RoomInfo{.seed = ap->get_seed(), .games = {}, .password = ap->has_password()});
      SendConnect();
    });
    ap->set_slot_refused_handler([this](const std::list<std::string>& errors) {
      SetState(ConnectionState::kRefused);
      frame.emplace_back(event::Refused{{errors.begin(), errors.end()}});
    });
    ap->set_slot_connected_handler([this](const json& slot_data) { OnSlotConnected(slot_data); });

    ap->set_items_received_handler([this](const std::list<APClient::NetworkItem>& received) {
      if (received.empty()) return;
      event::ItemsReceived e;
      e.index = received.front().index;
      for (const auto& i : received) {
        e.items.push_back({.index = i.index,
                           .item = i.item,
                           .location = i.location,
                           .player = i.player,
                           .flags = i.flags});
      }
      frame.emplace_back(std::move(e));
    });
    ap->set_location_info_handler([this](const std::list<APClient::NetworkItem>& items) {
      event::LocationInfo e;
      for (const auto& i : items) {
        e.items.push_back(
            {.location = i.location, .item = i.item, .receiver = i.player, .flags = i.flags});
      }
      frame.emplace_back(std::move(e));
    });
    ap->set_location_checked_handler([this](const std::list<int64_t>& locations) {
      frame.emplace_back(event::LocationsChecked{{locations.begin(), locations.end()}});
    });
    ap->set_print_json_handler([this](const json& command) { OnPrint(command); });
    ap->set_bounced_handler([this](const json& packet) {
      event::Bounced e;
      e.games = packet.value("games", std::vector<std::string>{});
      e.slots = packet.value("slots", std::vector<int>{});
      e.tags = packet.value("tags", std::vector<std::string>{});
      e.data = packet.value("data", json::object()).dump();
      frame.emplace_back(std::move(e));
    });
    ap->set_retrieved_handler([this](const std::map<std::string, json>& keys, const json& message) {
      event::Retrieved e;
      for (const auto& [k, v] : keys) e.keys[k] = v.dump();
      e.packet = message.dump();
      frame.emplace_back(std::move(e));
    });
    ap->set_set_reply_handler([this](const json& command) {
      frame.emplace_back(
          event::SetReply{.key = command.value("key", std::string()),
                          .value = command.value("value", json()).dump(),
                          .original_value = command.value("original_value", json()).dump()});
    });
  }

  void SendConnect() {
    if (!ap || ap->get_state() < APClient::State::ROOM_INFO) return;
    std::optional<std::string> name = slot_name;
    if (hooks.slot) name = hooks.slot(ap->get_seed());
    if (!name) return;

    std::list<std::string> t;
    {
      std::scoped_lock const lock(m);
      t = ToList(tags);
    }

    APClient::Version const version{
        .ma = cfg.client_version[0], .mi = cfg.client_version[1], .build = cfg.client_version[2]};
    ap->ConnectSlot(*name, password, cfg.items_handling, t, version);
  }

  void OnSlotConnected(const json& slot_data) {
    slot_connected = true;
    {
      std::scoped_lock const lock(m);
      state = ConnectionState::kConnected;
      // Unique within this loaded copy of the library: an ID kept from another session never
      // names this one's.
      static std::atomic<uint64_t> last_connection_id{0};
      connection_id = last_connection_id.fetch_add(1, std::memory_order_relaxed) + 1;
      players.clear();
      int last = 0;
      for (const auto& p : ap->get_players()) {
        if (p.team != ap->get_team_number()) continue;
        players[p.slot] = {p.alias, ap->get_player_game(p.slot)};
        last = std::max(last, p.slot);
      }

      // Item-link groups come after the players; apclientpp only tells their games.
      for (int s = last + 1, misses = 0; misses < 64; ++s) {
        const auto& game = ap->get_player_game(s);
        if (game.empty()) {
          ++misses;
          continue;
        }
        misses = 0;
        players[s] = {std::string(), game};
      }
    }

    auto checked = ap->get_checked_locations();
    auto missing = ap->get_missing_locations();
    frame.emplace_back(event::Connected{.team = ap->get_team_number(),
                                        .slot = ap->get_player_number(),
                                        .seed = ap->get_seed(),
                                        .slot_name = ap->get_slot(),
                                        .slot_data = slot_data.dump(),
                                        .checked_locations = {checked.begin(), checked.end()},
                                        .missing_locations = {missing.begin(), missing.end()},
                                        .connection_id = connection_id});
  }

  // PrintJSON is read here rather than through apclientpp's PrintJSONArgs, which reads
  // command["data"] on a const packet: a packet without "data" is undefined behaviour there (an
  // assertion in debug builds). Wrong types throw, and apclientpp drops the packet with a note.
  void OnPrint(const json& command) {
    event::PrintJSON e;
    e.type = command.value("type", std::string());
    auto data = command.find("data");
    if (data != command.end() && !data->is_null()) {
      if (!data->is_array()) throw std::runtime_error("PrintJSON: data is not a list");
      for (const auto& n : *data) {
        e.parts.push_back({.type = n.value("type", std::string()),
                           .text = n.value("text", std::string()),
                           .color = n.value("color", std::string()),
                           .player = n.value("player", 0),
                           .flags = n.value("flags", 0U),
                           .hint_status = n.value("hint_status", 0U)});
      }
    }

    if (auto it = command.find("receiving"); it != command.end()) e.receiving = it->get<int>();
    if (auto it = command.find("item"); it != command.end()) {
      e.item = Item{.index = -1,
                    .item = it->value("item", int64_t{0}),
                    .location = it->value("location", int64_t{0}),
                    .player = it->value("player", 0),
                    .flags = it->value("flags", 0U)};
    }
    if (auto it = command.find("found"); it != command.end()) e.found = it->get<bool>();
    if (auto it = command.find("team"); it != command.end()) e.team = it->get<int>();
    if (auto it = command.find("slot"); it != command.end()) e.slot = it->get<int>();
    if (auto it = command.find("countdown"); it != command.end()) e.countdown = it->get<int>();
    if (auto it = command.find("message"); it != command.end()) {
      e.message = it->get<std::string>();
    }
    if (auto it = command.find("tags"); it != command.end()) {
      e.tags = it->get<std::vector<std::string>>();
    }

    frame.emplace_back(std::move(e));
  }

  [[nodiscard]] bool IsConnected(uint64_t expected) const {
    std::scoped_lock const lock(m);
    return state == ConnectionState::kConnected && connection_id == expected &&
           active_request == requested_connection;
  }

  [[nodiscard]] bool ProgressDispatchFailed(uint64_t expected) const {
    std::scoped_lock const lock(m);
    return dispatch_failure == expected;
  }

  void SetProgressFailure(std::optional<uint64_t> failed) {
    std::scoped_lock const lock(m);
    dispatch_failure = failed;
  }

  [[nodiscard]] std::optional<uint64_t> CurrentConnection() const {
    std::scoped_lock const lock(m);
    if (state != ConnectionState::kConnected || active_request != requested_connection) {
      return std::nullopt;
    }
    return connection_id;
  }

  // Runs `f` with the connection if the slot is connected.
  void WhenConnected(std::function<void(APClient&)> f) {
    Post([this, f = std::move(f)] {
      if (ap && ap->get_state() == APClient::State::SLOT_CONNECTED) f(*ap);
    });
  }
};

Session::Session(SessionConfig config) : Session(std::move(config), Hooks{}) {}
Session::Session(SessionConfig config, Hooks hooks)
    : impl_(std::make_unique<Impl>(std::move(config), std::move(hooks))) {}
Session::~Session() = default;

void Session::Connect(std::string server, std::string slot_name, std::string password) {
  if (!TryConnect({.server = std::move(server),
                   .slot_name = std::move(slot_name),
                   .password = std::move(password)})) {
    ReportPostFailure("could not queue Archipelago connection change");
  }
}

void Session::Disconnect() {
  if (!TryDisconnect()) ReportPostFailure("could not queue Archipelago connection change");
}

bool Session::TryConnect(ConnectRequest connection) noexcept {
  try {
    impl_->PostConnection(
        [impl = impl_.get(), connection = std::move(connection)](uint64_t request) mutable {
          impl->server = std::move(connection.server);
          impl->slot_name = std::move(connection.slot_name);
          impl->password = std::move(connection.password);
          impl->MakeConnection(request, true);
        });
  } catch (...) {
    return false;
  }
  return true;
}

bool Session::TryDisconnect() noexcept {
  try {
    if (impl_->hooks.before_disconnect) impl_->hooks.before_disconnect();
    impl_->PostConnection(
        [impl = impl_.get()](uint64_t request) { impl->MakeConnection(request, false); });
  } catch (...) {
    return false;
  }
  return true;
}

void Session::ReportPostFailure(const char* message) noexcept {
  try {
    std::scoped_lock const lock(impl_->m);
    impl_->queue.emplace_back(event::Log{.level = Level::kError, .text = message});
  } catch (...) {
    return;  // There may also be no storage available for a diagnostic.
  }
}

bool Session::QueueProbe(uint64_t connection, std::string_view marker, uint64_t round) noexcept {
  try {
    if (impl_->hooks.before_probe) impl_->hooks.before_probe();
    impl_->Post([impl = impl_.get(), connection, keys = std::list<std::string>{std::string(marker)},
                 extras = json{{marker, round}}] {
      if (!impl->IsConnected(connection) || impl->ProgressDispatchFailed(connection) || !impl->ap) {
        return;
      }
      impl->ap->Sync();
      impl->ap->Get(keys, extras);
    });
  } catch (...) {
    return false;
  }
  return true;
}

void Session::ConnectSlot() {
  impl_->Post([impl = impl_.get()] { impl->SendConnect(); });
}

ConnectionState Session::State() const {
  std::scoped_lock const lock(impl_->m);
  return impl_->state;
}

bool Session::IsConnected(uint64_t connection_id) const {
  return impl_->IsConnected(connection_id);
}

bool Session::IsDisconnected() const {
  std::scoped_lock const lock(impl_->m);
  return impl_->state == ConnectionState::kDisconnected && !impl_->want_connection &&
         impl_->active_request == impl_->requested_connection;
}

bool Session::SendProgress(uint64_t connection_id, const std::vector<int64_t>& locations,
                           std::optional<int> status) noexcept {
  return QueueProgress(connection_id, locations, status, false);
}

bool Session::ProgressDispatchFailed(uint64_t connection) const {
  return impl_->ProgressDispatchFailed(connection);
}

bool Session::QueueProgress(uint64_t connection, const std::vector<int64_t>& locations,
                            std::optional<int> status, bool is_resend) noexcept {
  if (locations.empty() && !status && !is_resend) return true;
  try {
    if ((status || !locations.empty()) && impl_->hooks.before_progress) {
      impl_->hooks.before_progress();
    }
    impl_->Post([impl = impl_.get(), connection, locations = ToList(locations), status, is_resend] {
      if (!impl->IsConnected(connection) || !impl->ap ||
          impl->ap->get_state() != APClient::State::SLOT_CONNECTED) {
        return;
      }
      try {
        if ((status || !locations.empty()) && impl->hooks.before_dispatch_progress) {
          impl->hooks.before_dispatch_progress();
        }
        if (!locations.empty()) impl->ap->LocationChecks(locations);
        if (status) impl->ap->StatusUpdate(static_cast<APClient::ClientStatus>(*status));
        if (is_resend) impl->SetProgressFailure(std::nullopt);
      } catch (...) {
        impl->SetProgressFailure(connection);
        impl->Log(Level::kError, "could not send Archipelago progress");
      }
    });
  } catch (...) {
    return false;
  }
  return true;
}

std::vector<SessionEvent> Session::Poll() {
  std::scoped_lock const lock(impl_->m);
  return std::exchange(impl_->queue, {});
}

void Session::LocationChecks(const std::vector<int64_t>& locations) {
  if (locations.empty()) return;
  if (const auto id = impl_->CurrentConnection();
      id && !SendProgress(*id, locations, std::nullopt)) {
    ReportPostFailure("could not queue Archipelago location checks");
  }
}

void Session::LocationScouts(const std::vector<int64_t>& locations, int create_as_hint) {
  if (locations.empty()) return;
  impl_->WhenConnected([l = ToList(locations), create_as_hint](APClient& ap) {
    ap.LocationScouts(l, create_as_hint);
  });
}

void Session::StatusUpdate(int status) {
  if (const auto id = impl_->CurrentConnection(); id && !SendProgress(*id, {}, status)) {
    ReportPostFailure("could not queue Archipelago status");
  }
}

void Session::Say(std::string text) {
  impl_->WhenConnected([text = std::move(text)](APClient& ap) { ap.Say(text); });
}

void Session::SetTags(const std::vector<std::string>& tags) {
  {
    std::scoped_lock const lock(impl_->m);
    impl_->tags = tags;
  }
  impl_->WhenConnected([t = ToList(tags)](APClient& ap) { ap.ConnectUpdate(false, 0, true, t); });
}

void Session::Bounce(const std::string& data_json, const std::vector<std::string>& games,
                     const std::vector<int>& slots, const std::vector<std::string>& tags) {
  impl_->WhenConnected([data = ParseOr(data_json, json::object()), g = ToList(games),
                        s = ToList(slots),
                        t = ToList(tags)](APClient& ap) { ap.Bounce(data, g, s, t); });
}

void Session::Get(const std::vector<std::string>& keys, const std::string& extras_json) {
  impl_->WhenConnected([k = ToList(keys), extras = ParseOr(extras_json, json::object())](
                           APClient& ap) { ap.Get(k, extras); });
}

void Session::Set(SetRequest request) {
  impl_->WhenConnected([key = std::move(request.key), dflt = ParseOr(request.default_json, json()),
                        want_reply = request.want_reply,
                        ops = ParseOr(request.operations_json, json::array())](APClient& ap) {
    std::list<APClient::DataStorageOperation> list;
    for (const auto& op : ops) {
      list.push_back({.operation = op.value("operation", std::string("replace")),
                      .value = op.value("value", json())});
    }
    ap.Set(key, dflt, want_reply, list);
  });
}

void Session::SetNotify(const std::vector<std::string>& keys) {
  impl_->WhenConnected([k = ToList(keys)](APClient& ap) { ap.SetNotify(k); });
}

void Session::Sync() {
  impl_->WhenConnected([](APClient& ap) { ap.Sync(); });
}

void Session::RequestDataPackage(const std::vector<std::string>& games) {
  if (games.empty()) return;
  impl_->Post([impl = impl_.get(), g = ToList(games)] {
    if (impl->ap && impl->ap->get_state() >= APClient::State::ROOM_INFO) {
      impl->ap->GetDataPackage(g);
    }
  });
}

std::optional<std::string> Session::ItemName(int64_t item, const std::string& game) const {
  std::scoped_lock const lock(impl_->m);
  auto g = impl_->names.find(game);
  if (g == impl_->names.end()) return std::nullopt;
  auto it = g->second.items.find(item);
  if (it == g->second.items.end()) return std::nullopt;
  return it->second;
}

std::optional<std::string> Session::LocationName(int64_t location, const std::string& game) const {
  std::scoped_lock const lock(impl_->m);
  auto g = impl_->names.find(game);
  if (g == impl_->names.end()) return std::nullopt;
  auto it = g->second.locations.find(location);
  if (it == g->second.locations.end()) return std::nullopt;
  return it->second;
}

bool Session::HasDataPackage(const std::string& game) const {
  std::scoped_lock const lock(impl_->m);
  return impl_->names.contains(game);
}

std::string Session::PlayerName(int slot) const {
  std::scoped_lock const lock(impl_->m);
  auto it = impl_->players.find(slot);
  return it == impl_->players.end() ? std::string() : it->second.first;
}

std::string Session::PlayerGame(int slot) const {
  std::scoped_lock const lock(impl_->m);
  auto it = impl_->players.find(slot);
  return it == impl_->players.end() ? std::string() : it->second.second;
}

}  // namespace gml::archipelago
