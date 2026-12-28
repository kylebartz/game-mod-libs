// Copyright 2026 Kyle Bartz
// SPDX-License-Identifier: MIT

// A scripted stand-in for an Archipelago server, for tests: plain ws:// on 127.0.0.1 (an
// ephemeral port), in the same process, on IXWebSocket's server side. By default it answers like
// MultiServer 0.6.8 for one slot (RoomInfo on open, Connected with the item list in the same
// message, LocationChecks, LocationScouts, Sync, Get, Set, GetDataPackage); a test changes the
// room, intercepts commands with a hook, sends whatever it likes, and drops connections.
//
// Threads: IXWebSocket runs each connection on its own thread; the room, the hook and the log of
// commands are guarded by one recursive lock, so a hook may call back into the server. Sends and
// closes are queued, in order, for the server's own thread, which makes them outside that lock:
// IXWebSocket holds its locks while it calls the server, and takes them again to send, so sending
// under the server's lock could deadlock.
#ifndef ARCHIPELAGO_TESTS_FAKE_SERVER_H_
#define ARCHIPELAGO_TESTS_FAKE_SERVER_H_

#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "nlohmann/json.hpp"

#include "archipelago/internal/gml/archipelago/net_system.h"
#include "gml/archipelago/items.h"

namespace ix {
class WebSocket;
class WebSocketServer;
}  // namespace ix

namespace fake {

using json = nlohmann::json;
using Item = gml::archipelago::Item;

// What one of the slot's locations holds.
struct Placement {
  int64_t item = 0;
  int receiver = 1;  // the slot that gets it
  unsigned flags = 0;
};

struct Room {
  std::string seed = "11112222333344445555";
  std::string game = "Test Game";
  int team = 0;
  int slot = 1;
  std::string slot_name = "Player";
  std::map<int, std::string> players = {{1, "Player"}, {2, "Other"}};  // slot -> name
  std::map<int, std::string> games = {{1, "Test Game"}, {2, "Other Game"}};
  std::map<int64_t, Placement> locations;  // the slot's locations
  std::set<int64_t> checked;
  std::vector<Item> items;  // the slot's ReceivedItems list (index = position)
  std::map<std::string, json> storage;
  int goal_status = 0;  // the last StatusUpdate
  // Connected and the item list as two messages instead of one (MultiServer sends one).
  bool split_connected = false;
};

class Server;

// One client connection, for hooks.
class Conn {
 public:
  void Send(const json& commands);  // an array of commands
  void SendText(const std::string& text);
  void Close();
  // Connections are numbered from 1, in the order they opened.
  [[nodiscard]] int Id() const { return id_; }

 private:
  friend class Server;
  int id_ = 0;  // set before any hook sees the connection
  Server* server_ = nullptr;
  std::shared_ptr<ix::WebSocket> ws_;  // null once closed
};

class Server {
 public:
  explicit Server(Room room = {});
  ~Server();
  Server(const Server&) = delete;
  Server& operator=(const Server&) = delete;

  std::string Url() const;  // ws://127.0.0.1:<port>

  // Runs `f` on the room under the server's lock.
  template <typename F>
  auto WithRoom(F&& f) {
    std::scoped_lock const lock(m_);
    return std::forward<F>(f)(room_);
  }

  // Sees every client command before the default answer; returns true if it answered it itself
  // (then there is no default answer). Runs on the connection's thread under the server's lock.
  using Hook = std::function<bool(Conn&, const json& command)>;
  void SetHook(Hook hook);

  // To every open connection.
  void Send(const json& commands);
  void SendText(const std::string& text);
  // The slot receives new items (appended to its list): sent to open connections as
  // ReceivedItems, as MultiServer does.
  void Give(std::vector<Item> items);
  void Drop();   // closes every open connection; the server keeps listening
  void Stop();   // sends what is queued, then closes everything and stops listening
  void Start();  // listens again, on the same port

  // Every command clients sent, in order, with "conn" (its connection's number) added.
  std::vector<json> Commands(const std::string& cmd = {}) const;
  size_t Count(const std::string& cmd) const;
  int Connections() const;  // opened so far
  int OpenConnections() const;

  // The default answers, for hooks that only want to change or delay one.
  void Answer(Conn& c, const json& command);
  json RoomInfo() const;
  json ReceivedItems(int64_t index) const;  // ReceivedItems from `index` to the end
  static json ItemJson(const Item& item);

 private:
  friend class Conn;

  struct Outgoing {
    std::shared_ptr<ix::WebSocket> ws;
    std::string text;
    bool close = false;
  };
  void Post(Outgoing out);
  void SendPosted();  // the sender thread
  void WaitUntilSent();

  void OnOpen(Conn& c) const;
  void OnText(Conn& c, const std::string& text);
  bool Listen();

  gml::archipelago::NetSystemUse net_;  // first: released after every socket
  mutable std::recursive_mutex m_;
  Room room_;
  Hook hook_;
  std::vector<json> log_;
  int connections_ = 0;
  std::map<ix::WebSocket*, std::shared_ptr<Conn>> open_;
  int port_ = 0;
  std::unique_ptr<ix::WebSocketServer> server_;

  std::mutex out_m_;  // never held while sending, nor while taking m_
  std::condition_variable out_cv_;
  std::deque<Outgoing> out_;
  bool sending_ = false;
  bool quitting_ = false;
  std::thread sender_;  // last: started once the rest is ready
};

// Waits until `pred` holds, polling every millisecond. False on timeout.
bool WaitUntil(const std::function<bool()>& pred,
               std::chrono::milliseconds timeout = std::chrono::seconds(10));

}  // namespace fake

#endif  // ARCHIPELAGO_TESTS_FAKE_SERVER_H_
