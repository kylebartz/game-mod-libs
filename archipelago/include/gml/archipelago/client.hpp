// The Archipelago client: a session (session.hpp) for one slot, with Archipelago's correctness
// rules enforced: checks logged before they are sent, saves bound to their slot, items handed out
// exactly once per save, server rollbacks detected. See SPEC.md for what it promises and what a
// game integration must do. Every member function is thread-safe and never waits for the
// network; the game normally calls them all from its own thread.
#pragma once

#include <array>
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
#include "session.hpp"

namespace gml::archipelago {

struct Config {
  std::string game;                               // the apworld's game name, exactly
  std::string uuid;                               // optional; reported to the server only
  std::string mod_version;                        // recorded with every logged check
  std::array<int, 3> client_version = {0, 6, 8};  // the Archipelago version the mod supports
  // TLS trust: "" picks the platform's roots (the Windows store, or a CA bundle elsewhere),
  // a path to a PEM bundle, or "NONE" to skip verification (testing only).
  std::string ca_file;
  // Where check logs live. Required. The convention is an "archipelago" folder beside the
  // game's saves.
  std::filesystem::path check_log_dir;
  // Where the location, item list and data package caches live; empty: check_log_dir.
  std::filesystem::path cache_dir;
  // An unbound save binds to the first slot it connects to only after confirm_bind() (on
  // event::BindProposed). Off: it binds at once.
  bool confirm_bind = true;
};

enum class CheckResult {
  Sending,       // logged and being sent
  SavedOffline,  // logged; sends on reconnect
  SavedUnbound,  // logged in the save's own log; sends once the save is bound to a slot
  NoSave,        // no save loaded: ignored
};

// Who gives the own-world item at a checked location (see SPEC.md, "Own-world items at pickup").
enum class OwnItem {
  Deliver,       // the library: it is offered as a Found item
  AlreadyGiven,  // the game already gave it (a native pickup left in place): nothing is offered
};

namespace event {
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
// The loaded save belongs to another multiworld or slot: nothing is sent or received for it.
struct BindingProblem {
  enum class Kind {
    SeedMismatch,  // the server hosts another multiworld
    SlotMismatch,  // the connection is another slot
  } kind;
  std::string save_seed, server_seed;
  int save_slot = -1, server_slot = -1;
};
// The server's item list no longer matches what this save has received: its progress went
// backwards (restored from an older backup, or re-hosted without its save). No items are given
// to this save until it matches again (the host restores its latest save and the game
// reconnects) or the mod re-syncs (preview_resync(), resync()). Checks are still logged and sent.
struct ServerRollback {
  int64_t save_items = 0;         // entries this save has handled (N)
  int64_t server_items = 0;       // entries in the server's list now
  bool resync_available = false;  // the old list is on disk, so resync() can work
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
// The server confirmed one of this slot's logged checks. Once per location, ever: the
// confirmation is written to the check log, so resends, reconnects and later sessions don't
// raise it again.
struct CheckConfirmed {
  int64_t location = 0;
  std::optional<LocationContents> contents;  // what was there and for whom, if scouted
};
// The server's entries for items granted at pickup arrived and were applied without granting
// them again: no notification for them. Store client.binding() with the next save.
struct PickupsConfirmed {
  std::vector<Item> items;
};
}  // namespace event

// Session events the client passes on (the others it handles itself), and its own.
using Event =
    std::variant<event::Connected, event::Disconnected, event::Refused, event::BindProposed,
                 event::SaveBound, event::BindingProblem, event::ServerRollback, event::ResyncReady,
                 event::ServerRollbackResolved, event::CheckConfirmed, event::PickupsConfirmed,
                 event::PrintJSON, event::Bounced, event::Retrieved, event::SetReply, event::Log>;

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
  // Starts the I/O thread. Doesn't connect: call connect() when the game is ready to.
  explicit Client(Config config);
  ~Client();  // disconnects and joins the I/O thread
  Client(const Client&) = delete;
  Client& operator=(const Client&) = delete;

  // host[:port] (tries wss://, then ws://; port 38281 if none), or a ws:// or wss:// URL. A bound
  // save connects as its own slot, whatever `slot_name` says. After a drop the client
  // reconnects by itself until disconnect().
  void connect(std::string server, std::string slot_name, std::string password = {});
  void disconnect();
  ConnectionState state() const;

  // The save the player is in. A new save starts as SaveBinding::create(): unbound, with its own
  // check log, until it binds to the first slot it connects to.
  void load_save(const SaveBinding& binding);
  void unload_save();  // back at the main menu
  // What to store in the save, written in the same save write as the items' effects.
  SaveBinding binding() const;
  void confirm_bind();
  void decline_bind();  // stays unbound; proposed again on the next connect()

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
  // The game granted a Found item (index -1) from location `location`.
  bool mark_found(int64_t location);
  std::vector<HeldItem> held_items() const;
  // Whether the loaded save has received entry `index` (applied, not held).
  bool received(int64_t index) const;
  // The slot's whole item list as known this session (empty if the loaded save doesn't match).
  std::vector<Item> received_items() const;

  // After event::ServerRollback: whether it is still on.
  bool server_rollback() const;
  // What resync() would do now (NotNeeded unless there is a rollback, NotReady until
  // event::ResyncReady). Reads the old list from disk.
  ResyncPreview preview_resync() const;
  // Rebuilds the save against the server's current list and offers the items it doesn't have
  // (as Retry). Returns what it did; nothing changes unless the status is Available. Store
  // client.binding() with the next save.
  ResyncPreview resync();

  // The player reached a location: logged, then sent. An own-world item there is offered as a
  // Found item, unless the game says it already gave it.
  CheckResult check(int64_t location, OwnItem own_item = OwnItem::Deliver);
  void goal();
  bool collected(int64_t location) const;          // logged, or checked on the server
  std::vector<int64_t> missing_locations() const;  // known once connected
  std::vector<CheckInfo> checks() const;
  size_t pending_check_count() const;

  // What one of this slot's locations holds, from the scout at connect (cached on disk, so it
  // works offline once the slot has connected). Names are filled in once the data packages
  // they need are known.
  std::optional<LocationContents> lookup(int64_t location) const;
  // Makes the server hint these locations (LocationScouts with create_as_hint 2: a shop's
  // contents shown to their receivers). Batched; locations already checked or hinted on the
  // server, or asked for before in this connection, are left out. Waits for a connection.
  void hint_locations(std::vector<int64_t> locations);

  // Names from the data packages the client keeps: its own game's, and those of the games that
  // receive items from this slot's locations. `game` empty: the own game.
  std::optional<std::string> item_name(int64_t item, const std::string& game = {}) const;
  std::optional<std::string> location_name(int64_t location, const std::string& game = {}) const;
  std::string player_name(int slot) const;
  std::string player_game(int slot) const;

  // The rest of the protocol, as Session has it (checks, scouts, status and connecting are
  // the client's own).
  void say(std::string text);
  void set_tags(const std::vector<std::string>& tags);
  void bounce(const std::string& data_json, const std::vector<std::string>& games = {},
              const std::vector<int>& slots = {}, const std::vector<std::string>& tags = {});
  void get(const std::vector<std::string>& keys, const std::string& extras_json = "{}");
  void set(std::string key, const std::string& default_json, bool want_reply,
           const std::string& operations_json);
  void set_notify(const std::vector<std::string>& keys);

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace gml::archipelago
