// Copyright 2026 Kyle Bartz
// SPDX-License-Identifier: MIT

// The Archipelago protocol, and nothing else: one connection, its network on its own thread,
// server packets as events to pull, and plain send calls. No files except the data package
// cache, no saves, no item or check bookkeeping, no filtering. gml::archipelago (client.h)
// builds the correctness rules on top of it; a mod that does its own bookkeeping can use this
// alone. See SPEC.md ("The session").
//
// Every member function is thread-safe and never waits for the network. JSON values are passed
// as JSON text, so no JSON library is part of the interface.
#ifndef ARCHIPELAGO_INCLUDE_GML_ARCHIPELAGO_SESSION_H_
#define ARCHIPELAGO_INCLUDE_GML_ARCHIPELAGO_SESSION_H_

#include <array>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

#include "gml/archipelago/items.h"

namespace gml::archipelago {

struct SessionConfig {
  std::string game;                               // the apworld's game name, exactly
  std::string uuid;                               // optional; reported to the server only
  std::array<int, 3> client_version = {0, 6, 8};  // the Archipelago version the mod supports
  int items_handling = 0b111;                     // as in Connect
  // TLS trust: "" picks the platform's roots (the Windows store, or a CA bundle elsewhere),
  // a path to a PEM bundle, or "NONE" to skip verification (testing only).
  std::string ca_file;
  // Where data packages are cached (datapackage-<game>.json); empty: not cached.
  std::filesystem::path data_package_dir;
};

enum class ConnectionState : uint8_t {
  kDisconnected,  // not connected; after Connect(), retrying with backoff until Disconnect()
  kConnecting,    // socket open, waiting for the room / handshake
  kConnected,     // slot connected
  kRefused,       // the server refused the slot; Connect() again with other settings
};

// One part of a PrintJSON message, as the server sent it. For the id types ("item_id",
// "location_id", "player_id") `text` is the id; resolve it with the session's name lookups.
struct TextPart {
  std::string type;  // "text", "player_id", "item_id", "location_id", "color", ... ("" = text)
  std::string text;
  std::string color;
  int player = 0;  // for item_id and location_id: the slot whose game names it
  unsigned flags = 0;
  unsigned hint_status = 0;
};

// An item as LocationInfo reports it: what is at one of the slot's locations, and for whom.
struct ScoutedItem {
  int64_t location = 0;
  int64_t item = 0;
  int receiver = 0;  // the slot receiving it
  unsigned flags = 0;
};

namespace event {
struct RoomInfo {
  std::string seed;
  std::vector<std::string> games;
  bool password = false;
};
struct Connected {
  int team = 0, slot = 0;
  std::string seed, slot_name;
  std::string slot_data;  // JSON text
  std::vector<int64_t> checked_locations, missing_locations;
  uint64_t connection_id = 0;  // this slot connection, unique within one loaded library copy
};
struct Disconnected {};
struct Refused {
  std::vector<std::string> errors;  // InvalidSlot, InvalidPassword, ...
};
// ReceivedItems: `items[0]` is entry `index` of the slot's list.
struct ItemsReceived {
  int64_t index = 0;
  std::vector<Item> items;
};
// LocationInfo: the answer to a LocationScouts.
struct LocationInfo {
  std::vector<ScoutedItem> items;
};
// Locations the server now has as checked (from Connected and RoomUpdate).
struct LocationsChecked {
  std::vector<int64_t> locations;
};
// A PrintJSON packet, unfiltered.
struct PrintJSON {
  std::string type;  // ItemSend, ItemCheat, Hint, Join, Chat, ... ("" for a plain message)
  std::vector<TextPart> parts;
  std::optional<int> receiving;  // ItemSend, ItemCheat, Hint
  std::optional<Item> item;      // ItemSend, ItemCheat, Hint (index unused, player = finder)
  std::optional<bool> found;     // Hint
  std::optional<int> team, slot;
  std::optional<int> countdown;
  std::string message;  // Chat, ServerChat
  std::vector<std::string> tags;
};
struct Bounced {
  std::vector<std::string> games, tags;
  std::vector<int> slots;
  std::string data;  // JSON text
};
struct Retrieved {
  std::map<std::string, std::string> keys;  // key -> JSON text
  std::string packet;                       // the whole packet, JSON text (for extra fields)
};
struct SetReply {
  std::string key;
  std::string value, original_value;  // JSON text
};
// Names for these games' items and locations are now known (from the cache or the server).
struct DataPackage {
  std::vector<std::string> games;
};
struct Log {
  enum class Level : uint8_t { kInfo, kWarning, kError } level;
  std::string text;
};
}  // namespace event

// A Set packet: changes the data storage value at `key` by `operations_json`
// ([{"operation":"replace","value":...}]), starting from `default_json` if the key has none.
// `want_reply` asks for event::SetReply.
struct SetRequest {
  std::string key;
  std::string default_json = "null";
  bool want_reply = false;
  std::string operations_json;
};

using SessionEvent =
    std::variant<event::RoomInfo, event::Connected, event::Disconnected, event::Refused,
                 event::ItemsReceived, event::LocationInfo, event::LocationsChecked,
                 event::PrintJSON, event::Bounced, event::Retrieved, event::SetReply,
                 event::DataPackage, event::Log>;

class Session {
 public:
  explicit Session(SessionConfig config);  // starts the I/O thread; doesn't connect
  ~Session();                              // disconnects and joins the I/O thread
  Session(const Session&) = delete;
  Session& operator=(const Session&) = delete;

  // host[:port] (tries wss://, then ws://; port 38281 if none), or a ws:// or wss:// URL. On
  // every RoomInfo the session sends Connect for `slot_name`. After a drop it reconnects by
  // itself, with backoff, until Disconnect().
  void Connect(std::string server, std::string slot_name, std::string password = {});
  void Disconnect();
  [[nodiscard]] ConnectionState State() const;

  std::vector<SessionEvent> Poll();

  // --- sends (queued for the I/O thread; dropped while not connected unless noted) ---
  void LocationChecks(const std::vector<int64_t>& locations);
  // create_as_hint: 0 none, 1 hints, 2 hints, announcing only new ones.
  void LocationScouts(const std::vector<int64_t>& locations, int create_as_hint = 0);
  void StatusUpdate(int status);  // ClientStatus: 5 connected, 10 ready, 20 playing, 30 goal
  // Discards queued progress if the slot connection that owned it has closed or changed.
  // Returns false if the command could not be queued.
  [[nodiscard]] bool SendProgress(uint64_t connection_id, const std::vector<int64_t>& locations,
                                  std::optional<int> status) noexcept;
  void Say(std::string text);
  // Kept for later connections too; sent with ConnectUpdate when connected.
  void SetTags(const std::vector<std::string>& tags);
  void Bounce(const std::string& data_json, const std::vector<std::string>& games = {},
              const std::vector<int>& slots = {}, const std::vector<std::string>& tags = {});
  void Get(const std::vector<std::string>& keys, const std::string& extras_json = "{}");
  void Set(SetRequest request);
  void SetNotify(const std::vector<std::string>& keys);
  void Sync();
  // Fetches these games' data packages (event::DataPackage when they arrive). Games whose
  // cached package matches the room's checksum are known from RoomInfo on without fetching.
  void RequestDataPackage(const std::vector<std::string>& games);

  // --- what the session knows (empty / nullopt when it doesn't) ---
  [[nodiscard]] std::optional<std::string> ItemName(int64_t item, const std::string& game) const;
  [[nodiscard]] std::optional<std::string> LocationName(int64_t location,
                                                        const std::string& game) const;
  [[nodiscard]] bool HasDataPackage(const std::string& game) const;
  [[nodiscard]] std::string PlayerName(int slot) const;  // alias
  [[nodiscard]] std::string PlayerGame(int slot) const;

 private:
  friend class Client;
  // A fake server can delay a packet, but cannot hold this thread after the packet is handled
  // and before it dispatches queued sends. The test uses public calls and asserts on the wire.
  // std-exception: testing -- Control dispatch timing and inject enqueue failures
  // deterministically.
  friend struct SessionTestAccess;
  // The event, slot and tick hooks run on the I/O thread without the session's lock.
  struct Hooks {
    // Every event, in order, after the packet that caused it was handled. Return true to queue
    // it for Poll() too.
    std::function<bool(SessionEvent&)> event;
    // On RoomInfo: the slot to send Connect for, or nullopt to send none.
    std::function<std::optional<std::string>(const std::string& seed)> slot;
    std::function<void()> tick;  // every turn of the I/O loop, after the packets
    // Test fault injection on the thread that called SendProgress, before enqueueing.
    std::function<void()> before_progress;
    // Test fault injection before queueing a probe, on the I/O thread.
    std::function<void()> before_probe;
    std::function<void()> before_dispatch_progress;
    // Test fault injection on the thread that requested disconnection.
    std::function<void()> before_disconnect;
    // Test fault injection on the I/O thread as it queues a teardown event.
    std::function<void()> before_disconnect_event;
  };
  Session(SessionConfig config, Hooks hooks);
  struct ConnectRequest {
    std::string server;
    std::string slot_name;
    std::string password;
  };
  [[nodiscard]] bool TryConnect(ConnectRequest connection) noexcept;
  [[nodiscard]] bool TryDisconnect() noexcept;
  void ReportPostFailure(const char* message) noexcept;
  [[nodiscard]] bool QueueProgress(uint64_t connection, const std::vector<int64_t>& locations,
                                   std::optional<int> status, bool is_resend) noexcept;
  [[nodiscard]] bool ProgressDispatchFailed(uint64_t connection) const;
  [[nodiscard]] bool QueueProbe(uint64_t connection, std::string_view marker,
                                uint64_t round) noexcept;
  void ConnectSlot();  // sends Connect again now (the slot to connect changed)
  [[nodiscard]] bool IsConnected(uint64_t connection_id) const;
  [[nodiscard]] bool IsDisconnected() const;

  struct Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace gml::archipelago

#endif  // ARCHIPELAGO_INCLUDE_GML_ARCHIPELAGO_SESSION_H_
