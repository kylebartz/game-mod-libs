// The Archipelago client: one connection to one slot, its network on its own thread.
// See DESIGN.md for what it promises. Every member function is thread-safe and never waits for
// the network; the game normally calls them all from its own thread.
#pragma once

#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <variant>
#include <vector>

#include "check_log.hpp"
#include "items.hpp"

namespace apc {

struct Config {
  std::string game;  // the apworld's game name, exactly
  // host[:port] (tries wss://, then ws://; port 38281 if none), or a ws:// or wss:// URL
  std::string server = "localhost:38281";
  std::string slot_name;  // for a new save; a bound save connects as its own slot
  std::string password;
  std::string uuid;                   // optional; reported to the server only
  std::string mod_version;            // recorded with every logged check
  int client_version[3] = {0, 6, 8};  // the Archipelago version the mod supports
  bool death_link = false;
  // TLS trust: "" picks the platform's roots (the Windows store, or a CA bundle elsewhere),
  // a path to a PEM bundle, or "NONE" to skip verification (testing only).
  std::string ca_file;
  // Prints (event::Print) for the UI. In a big multiworld most messages are about other
  // players; by default only those that involve this slot are passed on, at most
  // `prints_per_second` on average (bursts of twice that), with a note of how many were dropped.
  bool print_others_items = false;
  int prints_per_second = 5;
  // Where the check log of a seed and slot lives. Required. The convention is
  // <the game's save folder>/archipelago/ + CheckLog::file_name(seed, slot).
  std::function<std::filesystem::path(const std::string& seed, int slot)> check_log_path;
};

enum class ConnectionState {
  Disconnected,  // not connected; retrying with backoff unless stopped
  Connecting,    // socket open, waiting for the room / handshake
  Connected,     // slot connected
  Refused,       // the server refused the slot; change the settings and connect() again
};

enum class CheckResult {
  Sending,       // logged and being sent
  SavedOffline,  // logged; sends on reconnect
  Held,          // the save isn't bound yet: kept in memory until it is (see DESIGN.md)
  NoSave,        // no save loaded: ignored
};

namespace event {
struct Connected {
  int team = 0, slot = 0;
  std::string slot_data;  // JSON text
};
struct Disconnected {};
struct Refused {
  std::vector<std::string> errors;  // InvalidSlot, InvalidPassword, ...
};
struct SaveBound {
  SaveBinding binding;  // store it in the save
};
struct BindingProblem {
  enum class Kind { SeedMismatch, SlotMismatch, ServerRolledBack } kind;
  std::string message;  // for the player
};
struct ItemsAvailable {
  size_t count = 0;
};
struct ChecksConfirmed {
  std::vector<int64_t> locations;
};
struct Print {
  std::string text;
  std::string type;  // PrintJSON type (ItemSend, Chat, ...), empty for plain prints
};
struct DeathLink {
  std::string source, cause;
  double time = 0;
};
struct Log {
  enum class Level { Info, Warning, Error } level;
  std::string text;
};
}  // namespace event

using Event = std::variant<event::Connected, event::Disconnected, event::Refused, event::SaveBound,
                           event::BindingProblem, event::ItemsAvailable, event::ChecksConfirmed,
                           event::Print, event::DeathLink, event::Log>;

struct CheckInfo {
  int64_t location = 0;
  std::string time;
  bool confirmed = false;  // the server has it; otherwise pending
};

class Client {
 public:
  // Starts the I/O thread and connects to config.server.
  explicit Client(Config config);
  ~Client();  // disconnects and joins the I/O thread
  Client(const Client&) = delete;
  Client& operator=(const Client&) = delete;

  // Connect to another server or slot (or again after Refused). Empty strings keep the current
  // values.
  void connect(std::string server = {}, std::string slot_name = {}, std::string password = {});
  void disconnect();
  ConnectionState state() const;

  // The save the player is in. An unbound binding is a new save; it is bound at the next
  // connection (event::SaveBound). Opens the save's check log.
  void load_save(const SaveBinding& binding);
  void unload_save();  // back at the main menu
  SaveBinding binding() const;

  std::vector<Event> poll();

  // Up to `max` of the items the loaded save still has to apply, in order; all CatchUp or all
  // Live. Take a budget's worth per tick and continue next tick.
  ItemBatch pending_items(size_t max = SIZE_MAX) const;
  // The game applied the first `count` of the pending items, effects included. Advances the
  // binding's applied_count, which the game stores with its next save (never one per item).
  // False if fewer than `count` are pending.
  bool mark_applied(size_t count);
  // The slot's whole item list as known this session (empty if the loaded save doesn't match
  // it), e.g. for a "re-apply unique items" action.
  std::vector<Item> received_items() const;
  // An item the game can't apply as is (an inventory cap, say). Reported as an event::Log, so
  // it is never silent. The game still decides: leave it pending and retry, or convert it into
  // something else and mark it applied.
  void report_overflow(const Item& item, const std::string& what);
  // What the server placed at one of the slot's locations, from the one LocationScouts sent at
  // connect. Here `player` is the slot receiving it.
  std::optional<Item> scouted(int64_t location) const;

  CheckResult check(int64_t location);
  void goal();
  bool collected(int64_t location) const;  // logged, or checked on the server
  // The slot's locations not collected yet (known once connected).
  std::vector<int64_t> missing_locations() const;
  std::vector<CheckInfo> checks() const;
  size_t pending_check_count() const;

  void say(std::string text);
  void send_death(std::string cause);

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace apc
