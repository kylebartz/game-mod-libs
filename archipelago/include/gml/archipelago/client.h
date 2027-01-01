// Copyright 2026 Kyle Bartz
// SPDX-License-Identifier: MIT

// The Archipelago client: a session (session.h) for one slot, with Archipelago's correctness
// rules enforced: checks logged before they are sent, saves bound to their slot, items handed out
// exactly once per save, server rollbacks detected. See SPEC.md for what it promises and what a
// game integration must do. Every member function is thread-safe and never waits for the
// network; the game normally calls them all from its own thread.
#ifndef ARCHIPELAGO_INCLUDE_GML_ARCHIPELAGO_CLIENT_H_
#define ARCHIPELAGO_INCLUDE_GML_ARCHIPELAGO_CLIENT_H_

#include <array>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <variant>
#include <vector>

#include "gml/archipelago/check_log.h"
#include "gml/archipelago/item_list_cache.h"
#include "gml/archipelago/items.h"
#include "gml/archipelago/location_cache.h"
#include "gml/archipelago/session.h"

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
  // An unbound save binds to the first slot it connects to after AnswerBind() confirms
  // its event::BindProposed. Off: it binds at once.
  bool confirm_bind = true;
};

enum class CheckResult : uint8_t {
  kSending,           // logged and being sent
  kSavedOffline,      // logged; this call did not queue a send
  kSavedUnbound,      // logged in the save's own log; sends once the save is bound to a slot
  kNoSave,            // no save loaded: ignored
  kRetryGrantReport,  // logged; retry the kAlreadyGiven report before pulling items
};

// Who gives the own-world item at a checked location (see SPEC.md, "Own-world items at pickup").
enum class OwnItem : uint8_t {
  kDeliver,       // the library: it is offered as a Found item
  kAlreadyGiven,  // the game already gave it (a native pickup left in place): nothing is offered
};

enum class BindDecision : uint8_t { kConfirm, kDecline };

namespace event {
// The unbound save can bind to this slot: answer with AnswerBind().
struct BindProposed {
  std::string seed;
  int slot = 0;
  std::string slot_name;
  size_t unbound_checks = 0;  // checks the save made so far, which would go to this slot
  uint64_t proposal_id = 0;   // unique to this proposal within the Client
};
// The save is now bound; store client.Binding() with the next save.
struct SaveBound {
  SaveBinding binding;
  size_t merged_checks = 0;
};
// The loaded save belongs to another multiworld or slot: nothing is sent or received for it.
struct BindingProblem {
  enum class Kind : uint8_t {
    kSeedMismatch,  // the server hosts another multiworld
    kSlotMismatch,  // the connection is another slot
  } kind;
  std::string save_seed, server_seed;
  int save_slot = -1, server_slot = -1;
};
// The server's item list no longer matches what this save has received: its progress went
// backwards (restored from an older backup, or re-hosted without its save). No items are given
// to this save until it matches again (the host restores its latest save and the game
// reconnects) or the mod re-syncs (PreviewResync(), Resync()). Checks are still logged and sent.
struct ServerRollback {
  int64_t save_items = 0;         // entries this save has handled (N)
  int64_t server_items = 0;       // entries in the server's list now
  bool resync_available = false;  // the old list is on disk, so Resync() can work
};
// During a rollback: the server has processed every check the client resent, so the items for
// them are in its list and PreviewResync() is meaningful (it reports kNotReady before this).
struct ResyncReady {
  bool available = false;  // the preview's status is kAvailable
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
// them again: no notification for them. Store client.Binding() with the next save.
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

// The Archipelago client for one game: a session to the server and the loaded save's binding,
// check log and items, with SPEC.md's rules between them. Its events come out of Poll().
class Client {
 public:
  // Starts the I/O thread. Doesn't connect: call Connect() when the game is ready to.
  explicit Client(Config config);
  ~Client();  // disconnects and joins the I/O thread
  Client(const Client&) = delete;
  Client& operator=(const Client&) = delete;

  // host[:port] (tries wss://, then ws://; port 38281 if none), or a ws:// or wss:// URL. A bound
  // save connects as its own slot, whatever `slot_name` says. After a drop the client
  // reconnects by itself until Disconnect().
  void Connect(std::string server, std::string slot_name, std::string password = {});
  // Requests the same connection change. On failure the request did not queue: nothing is
  // logged, the current connection and its proposal stay as they were, and the earlier request
  // stays the latest. The caller handles the error. True means only queued: the server can still
  // be unreachable or refuse the slot (event::Refused).
  [[nodiscard]] bool RequestConnect(std::string server, std::string slot_name,
                                    std::string password = {}) noexcept;
  void Disconnect();  // and stays disconnected until the next Connect()
  // Requests the same disconnect. On failure the request did not queue and the session stays
  // as it was. The caller handles the error.
  [[nodiscard]] bool RequestDisconnect() noexcept;
  [[nodiscard]] ConnectionState State() const;
  // Whether the connection of an event::Connected is the one the latest Connect(),
  // RequestConnect() or Disconnect() asked for, and still connected. Connection IDs are unique
  // within one loaded copy of this library, so another Client's ID from it is never connected
  // here; a copy loaded again (a reloaded module that links it) numbers from the start.
  [[nodiscard]] bool IsConnected(uint64_t connection_id) const noexcept;

  // True at startup or after the latest request has finished disconnecting. False while a
  // connection request is pending or the library is waiting to reconnect after a drop.
  [[nodiscard]] bool IsDisconnected() const noexcept;

  // The save the player is in. A new save starts as SaveBinding::Create(): unbound, with its own
  // check log, until it binds to the first slot it connects to.
  void LoadSave(const SaveBinding& binding);
  void UnloadSave();  // back at the main menu
  // What to store in the save, written in the same save write as the items' effects.
  [[nodiscard]] SaveBinding Binding() const;
  // Compatibility calls answer the current proposal without checking its identity.
  void ConfirmBind();  // can open, merge and rename logs and read caches synchronously
  void DeclineBind();  // stays unbound; proposed again on the next Connect()
  // Answers only the named current proposal. False if it was superseded, already
  // answered, or the room disconnected. Use this when validating an event from Poll().
  // Confirmation can open, merge and rename logs and read caches synchronously. A current
  // answer that encounters an operational error reports it through Log, when available.
  [[nodiscard]] bool AnswerBind(uint64_t proposal_id, BindDecision decision) noexcept;
  // Whether AnswerBind(proposal_id, ...) would reach a current proposal now: false once it is
  // declined or its confirmation commits, the save is unloaded or any save is loaded (the same
  // binding again included), or its connection is retired. A confirmation that failed before
  // committing leaves it current unless it was replaced: one that found new checks in the save's
  // log retires it and proposes again, so those checks need a fresh answer. Lets a game show
  // only a proposal it can still answer.
  [[nodiscard]] bool IsProposalCurrent(uint64_t proposal_id) const noexcept;

  // The events since the last call, in order (SPEC.md, "Events"). Call it every frame.
  std::vector<Event> Poll();

  // Up to `max` items to apply: own-world finds first (Found), then held ones due for a retry,
  // then new ones in order. Take a budget's worth per tick and continue next tick; report each
  // item before the next call.
  ItemBatch PendingItems(size_t max = SIZE_MAX);
  [[nodiscard]] size_t PendingCount() const;  // the items waiting to be applied
  // The game applied entry `index` (the next new one, or a held one).
  [[nodiscard]] bool MarkApplied(int64_t index);
  // The game can't apply entry `index` now. It is held with a reason and later items keep
  // flowing; it is offered again after RetryHeld() and in the next session.
  [[nodiscard]] bool MarkHeld(int64_t index, HoldKind kind, std::string reason);
  void RetryHeld();  // at a safe point the game chooses
  // The game granted a Found item (index -1) from location `location`.
  // If recording fails, repeat the report before pulling more items.
  [[nodiscard]] bool MarkFound(int64_t location);
  // Defer a Found item by location, or update its reason on retry.
  [[nodiscard]] bool MarkFoundHeld(int64_t location, HoldKind kind, std::string reason);
  [[nodiscard]] std::vector<HeldItem> HeldItems() const;  // with their kinds and reasons
  // Whether the loaded save has received entry `index` (applied, not held).
  [[nodiscard]] bool Received(int64_t index) const;
  // The slot's whole item list as known this session (empty if the loaded save doesn't match).
  [[nodiscard]] std::vector<Item> ReceivedItems() const;

  // After event::ServerRollback: whether it is still on.
  [[nodiscard]] bool InServerRollback() const;
  // What Resync() would do now (kNotNeeded unless there is a rollback, kNotReady until
  // event::ResyncReady). Reads the old list from disk; kUnavailable means no matching cached list.
  [[nodiscard]] ResyncPreview PreviewResync() const;
  // Rebuilds the save against the server's current list and offers the items it doesn't have
  // (as Retry). Returns what it did; nothing changes unless the status is kAvailable. If it
  // cannot prepare the plan or retries, returns only kUnavailable. Call Resync() again to retry.
  // Store client.Binding() with the next save.
  [[nodiscard]] ResyncPreview Resync();

  // The player reached a location: logged, then sent. An own-world item there is offered as a
  // Found item, unless the game says it already gave it. On kRetryGrantReport, repeat the
  // kAlreadyGiven report before pulling items or saving the game's grant.
  [[nodiscard]] CheckResult Check(int64_t location, OwnItem own_item = OwnItem::kDeliver);
  void Goal();  // the slot's goal reached: logged, then sent
  [[nodiscard]] bool Collected(int64_t location) const;         // logged, or checked on the server
  [[nodiscard]] std::vector<int64_t> MissingLocations() const;  // known once connected
  [[nodiscard]] std::vector<CheckInfo> Checks() const;          // the loaded save's logged checks
  [[nodiscard]] size_t PendingCheckCount() const;

  // What one of this slot's locations holds, from the scout at connect (cached on disk, so it
  // works offline once the slot has connected). Names are filled in once the data packages
  // they need are known.
  [[nodiscard]] std::optional<LocationContents> Lookup(int64_t location) const;
  // Makes the server hint these locations (LocationScouts with create_as_hint 2: a shop's
  // contents shown to their receivers). Batched; locations already checked or hinted on the
  // server, or asked for before in this connection, are left out. Waits for a connection.
  void HintLocations(std::vector<int64_t> locations);

  // Names from the data packages the client keeps: its own game's, and those of the games that
  // receive items from this slot's locations. `game` empty: the own game.
  [[nodiscard]] std::optional<std::string> ItemName(int64_t item,
                                                    const std::string& game = {}) const;
  [[nodiscard]] std::optional<std::string> LocationName(int64_t location,
                                                        const std::string& game = {}) const;
  [[nodiscard]] std::string PlayerName(int slot) const;
  [[nodiscard]] std::string PlayerGame(int slot) const;

  // The rest of the protocol, as Session has it (checks, scouts, status and connecting are
  // the client's own).
  void Say(std::string text);
  void SetTags(const std::vector<std::string>& tags);
  void Bounce(const std::string& data_json, const std::vector<std::string>& games = {},
              const std::vector<int>& slots = {}, const std::vector<std::string>& tags = {});
  void Get(const std::vector<std::string>& keys, const std::string& extras_json = "{}");
  void Set(SetRequest request);
  void SetNotify(const std::vector<std::string>& keys);

 private:
  // std-exception: testing -- Inject failures at boundaries hidden from the game and server.
  friend struct ClientTestAccess;
  enum class Operation : uint8_t {
    kPropose,
    kBind,
    kAfterLogMerge,
    kAfterBind,
    kConnect,
    kDisconnect,
    kDisconnectEvent,
    kPrepareProgress,
    kSendProgress,
    kAfterTick,
    kPrepareProbe,
    kQueueProbe,
    kLoadSave,
    kAttachSave,
    kLoadLocations,
    kPackageNames,
    kFallbackName,
    kDispatchProgress,
    kPrepareFoundRetry,
    kReportItemWarning,
    kRecordPickupEvidence,
    kConfirmPickup,
    kRecordFoundGrant,
    kPublishPickupConfirmation,
    kPrepareResyncFoundRetries,
    kPrepareResyncPlan
  };
  Client(Config config, std::function<void(Operation)> before_operation);
  [[nodiscard]] bool AnswerCurrentBind(std::optional<uint64_t> proposal_id,
                                       BindDecision decision) noexcept;

  struct Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace gml::archipelago

#endif  // ARCHIPELAGO_INCLUDE_GML_ARCHIPELAGO_CLIENT_H_
