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
#pragma once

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
#include <vector>

#include <gml/archipelago/items.hpp>
#include <nlohmann/json.hpp>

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
  void send(const json& commands);  // an array of commands
  void send_text(const std::string& text);
  void close();
  // NOLINTNEXTLINE(*-non-private-member-variables-in-classes) -- set before any hook sees it
  int id = 0;  // connections are numbered from 1, in the order they opened

 private:
  friend class Server;
  Server* server_ = nullptr;
  std::shared_ptr<ix::WebSocket> ws_;  // null once closed
};

class Server {
 public:
  explicit Server(Room room = {});
  ~Server();
  Server(const Server&) = delete;
  Server& operator=(const Server&) = delete;

  std::string url() const;  // ws://127.0.0.1:<port>

  // Runs `f` on the room under the server's lock.
  template <typename F>
  auto with_room(F&& f) {
    std::scoped_lock const lock(m_);
    return std::forward<F>(f)(room_);
  }

  // Sees every client command before the default answer; returns true if it answered it itself
  // (then there is no default answer). Runs on the connection's thread under the server's lock.
  using Hook = std::function<bool(Conn&, const json& command)>;
  void set_hook(Hook hook);

  // To every open connection.
  void send(const json& commands);
  void send_text(const std::string& text);
  // The slot receives new items (appended to its list): sent to open connections as
  // ReceivedItems, as MultiServer does.
  void give(std::vector<Item> items);
  void drop();   // closes every open connection; the server keeps listening
  void stop();   // sends what is queued, then closes everything and stops listening
  void start();  // listens again, on the same port

  // Every command clients sent, in order, with "conn" (its connection's number) added.
  std::vector<json> commands(const std::string& cmd = {}) const;
  size_t count(const std::string& cmd) const { return commands(cmd).size(); }
  int connections() const;  // opened so far
  int open_connections() const;

  // The default answers, for hooks that only want to change or delay one.
  void answer(Conn& c, const json& command);
  json room_info() const;
  json received_items(int64_t index) const;  // ReceivedItems from `index` to the end
  static json item_json(const Item& item);

 private:
  friend class Conn;

  struct Outgoing {
    std::shared_ptr<ix::WebSocket> ws;
    std::string text;
    bool close = false;
  };
  void post(Outgoing out);
  void send_posted();  // the sender thread
  void wait_until_sent();

  void on_open(Conn& c) const;
  void on_text(Conn& c, const std::string& text);
  bool listen();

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
bool wait_until(const std::function<bool()>& pred,
                std::chrono::milliseconds timeout = std::chrono::seconds(10));

}  // namespace fake
