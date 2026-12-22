// The Archipelago client: one connection to one slot, its network on its own thread.
// See SPEC.md for what it promises and what a game integration must do. Every member function
// is thread-safe and never waits for the network; the game normally calls them all from its own
// thread.
#pragma once

#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <variant>
#include <vector>

#include "check_log.hpp"
#include "item_list_cache.hpp"
#include "items.hpp"
#include "location_cache.hpp"

namespace gml::archipelago {

struct Config {
  std::string game;  // the apworld's game name, exactly
  // host[:port] (tries wss://, then ws://; port 38281 if none), or a ws:// or wss:// URL
  std::string server = "localhost:38281";
  std::string slot_name;  // for an unbound save; a bound save connects as its own slot
  std::string password;
  std::string uuid;                   // optional; reported to the server only
  std::string mod_version;            // recorded with every logged check
  int client_version[3] = {0, 6, 8};  // the Archipelago version the mod supports
  bool death_link = false;
  // TLS trust: "" picks the platform's roots (the Windows store, or a CA bundle elsewhere),
  // a path to a PEM bundle, or "NONE" to skip verification (testing only).
  std::string ca_file;
  // Where check logs live. Required. The convention is an "archipelago" folder beside the
  // game's saves.
  std::filesystem::path check_log_dir;
  // Where the location cache lives; empty: check_log_dir.
  std::filesystem::path cache_dir;
  // An unbound save binds to the first slot it connects to only after confirm_bind() (on
  // event::BindProposed). Off: it binds at once.
  bool confirm_bind = true;
  // Own-world items at pickup: when a bound save checks a location whose scouted item is for
  // this slot, the item is offered at once (ItemBatch::Mode::Found) instead of waiting for the
  // server. Off: every item waits for the server. See SPEC.md.
  bool grant_own_items_at_pickup = true;
  // Prints (event::Print) for the UI. In a big multiworld most messages are about other
  // players; by default only those that involve this slot are passed on, at most
  // `prints_per_second` on average (bursts of twice that), with a note of how many were dropped.
  bool print_others_items = false;
  int prints_per_second = 5;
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
  SavedUnbound,  // logged in the save's own log; sends once the save is bound to a slot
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
// The unbound save can bind to this slot: answer with confirm_bind() or decline_bind().
struct BindProposed {
  std::string seed;
  int slot = 0;
  std::string slot_name;
  size_t unbound_checks = 0;  // checks the save made so far, which would go to this slot
};
// The save is now bound; store client.binding() with the next save.
struct SaveBound {
  SaveBinding binding;
  size_t merged_checks = 0;
};
struct BindingProblem {
  enum class Kind {
    SeedMismatch,  // the server hosts another multiworld
    SlotMismatch,  // the connection is another slot
  } kind;
  std::string message;  // for the player
};
// The server's item list no longer matches what this save has received: its progress went
// backwards (restored from an older backup, or re-hosted without its save). No items are given
// to this save until it matches again (the host restores its latest save and the game
// reconnects) or the mod re-syncs (preview_resync(), resync()). Checks are still logged and sent.
struct ServerRollback {
  int64_t save_items = 0;         // entries this save has handled (N)
  int64_t server_items = 0;       // entries in the server's list now
  bool resync_available = false;  // the old list is on disk, so resync() can work
  std::string message;            // for the player
};
// During a rollback: the server has processed every check the client resent, so the items for
// them are in its list and preview_resync() is meaningful (it reports NotReady before this).
struct ResyncReady {
  bool available = false;  // the preview's status is Available
};
// The rollback is over: the server's list matches again, or the save was re-synced.
struct ServerRollbackResolved {
  bool by_resync = false;
};
struct ItemsAvailable {
  size_t count = 0;
};
struct ChecksConfirmed {
  std::vector<int64_t> locations;
};
// The server's entries for items granted at pickup arrived and were applied without granting
// them again: no notification for them. Store client.binding() with the next save.
struct PickupsConfirmed {
  std::vector<Item> items;
};
struct Print {
  std::string text;
  std::string type;  // PrintJSON type (ItemSend, Chat, ...), empty for the library's own notes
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

using Event =
    std::variant<event::Connected, event::Disconnected, event::Refused, event::BindProposed,
                 event::SaveBound, event::BindingProblem, event::ServerRollback, event::ResyncReady,
                 event::ServerRollbackResolved, event::ItemsAvailable, event::ChecksConfirmed,
                 event::PickupsConfirmed, event::Print, event::DeathLink, event::Log>;

struct CheckInfo {
  int64_t location = 0;
  std::string time;
  bool confirmed = false;  // the server has it; otherwise pending
};

struct HeldItem {
  Item item;  // index, item, location and finding player
  HoldKind kind = HoldKind::Temporary;
  std::string reason;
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

  // The save the player is in. A new save starts as SaveBinding::create(): unbound, with its own
  // check log, until it binds to the first slot it connects to.
  void load_save(const SaveBinding& binding);
  void unload_save();  // back at the main menu
  // What to store in the save, written in the same save write as the items' effects.
  SaveBinding binding() const;
  void confirm_bind();
  void decline_bind();  // stays unbound; proposed again on the next connection

  std::vector<Event> poll();

  // Up to `max` items to apply: own-world finds first (Found), then held ones due for a retry,
  // then new ones in order. Take a budget's worth per tick and continue next tick; report each
  // item before the next call.
  ItemBatch pending_items(size_t max = SIZE_MAX);
  size_t pending_count() const;
  // The game applied entry `index` (the next new one, or a held one).
  bool mark_applied(int64_t index);
  // The game can't apply entry `index` now. It is held with a reason and later items keep
  // flowing; it is offered again after retry_held() and in the next session.
  bool mark_held(int64_t index, HoldKind kind, std::string reason);
  void retry_held();  // at a safe point the game chooses

  // After event::ServerRollback: whether it is still on.
  bool server_rollback() const;
  // What resync() would do now (NotNeeded unless there is a rollback, NotReady until
  // event::ResyncReady). Reads the old list from disk.
  ResyncPreview preview_resync() const;
  // Rebuilds the save against the server's current list and offers the items it doesn't have
  // (as Retry). Returns what it did; nothing changes unless the status is Available. Store
  // client.binding() with the next save.
  ResyncPreview resync();
  // The game granted a Found item (index -1) from location `location`.
  bool mark_found(int64_t location);
  std::vector<HeldItem> held_items() const;
  // Whether the loaded save has received entry `index` (applied, not held).
  bool received(int64_t index) const;
  // The slot's whole item list as known this session (empty if the loaded save doesn't match).
  std::vector<Item> received_items() const;

  // What one of this slot's locations holds, from the scout at connect (cached on disk, so it
  // works offline once the slot has connected).
  std::optional<LocationContents> lookup(int64_t location) const;

  CheckResult check(int64_t location);
  void goal();
  bool collected(int64_t location) const;          // logged, or checked on the server
  std::vector<int64_t> missing_locations() const;  // known once connected
  std::vector<CheckInfo> checks() const;
  size_t pending_check_count() const;

  void say(std::string text);
  void send_death(std::string cause);

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace gml::archipelago
