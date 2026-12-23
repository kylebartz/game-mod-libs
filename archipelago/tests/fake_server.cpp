#include "fake_server.hpp"

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <functional>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <ixwebsocket/IXConnectionState.h>
#include <ixwebsocket/IXNetSystem.h>
#include <ixwebsocket/IXWebSocket.h>
#include <ixwebsocket/IXWebSocketMessage.h>
#include <ixwebsocket/IXWebSocketMessageType.h>
#include <ixwebsocket/IXWebSocketServer.h>

namespace fake {

void Conn::send(const json& commands) { send_text(commands.dump()); }
void Conn::send_text(const std::string& text) {
  if (ws_) server_->post({.ws = ws_, .text = text});
}
void Conn::close() {
  if (ws_) server_->post({.ws = ws_, .text = {}, .close = true});
}

Server::Server(Room room) : room_(std::move(room)) {
  ix::initNetSystem();
  if (!listen()) throw std::runtime_error("fake server: can't listen on 127.0.0.1");
  sender_ = std::thread([this] {
    try {
      send_posted();
    } catch (const std::exception& e) {  // a lock that fails to unlock: the test can't go on
      std::fprintf(stderr, "fake server: %s\n", e.what());
      std::abort();
    }
  });
}

Server::~Server() {
  stop();

  {
    std::scoped_lock const lock(out_m_);
    quitting_ = true;
  }
  out_cv_.notify_all();
  sender_.join();

  ix::uninitNetSystem();
}

void Server::post(Outgoing out) {
  {
    std::scoped_lock const lock(out_m_);
    out_.push_back(std::move(out));
  }
  out_cv_.notify_all();
}

void Server::send_posted() {
  std::unique_lock lock(out_m_);
  for (;;) {
    out_cv_.wait(lock, [this] { return quitting_ || !out_.empty(); });
    if (out_.empty()) return;
    auto out = std::move(out_.front());
    out_.pop_front();
    sending_ = true;
    lock.unlock();

    if (out.close) {
      out.ws->close();
    } else {
      out.ws->sendText(out.text);
    }
    out.ws.reset();

    lock.lock();
    sending_ = false;
    out_cv_.notify_all();
  }
}

void Server::wait_until_sent() {
  std::unique_lock lock(out_m_);
  out_cv_.wait(lock, [this] { return out_.empty() && !sending_; });
}

bool Server::listen() {
  server_ = std::make_unique<ix::WebSocketServer>(port_, "127.0.0.1");
  server_->disablePerMessageDeflate();  // keeps frames simple; the client copes either way

  server_->setOnClientMessageCallback(
      [this, ix_server = server_.get()](const std::shared_ptr<ix::ConnectionState>&,
                                        ix::WebSocket& ws, const ix::WebSocketMessagePtr& msg) {
        std::scoped_lock const lock(m_);
        if (msg->type == ix::WebSocketMessageType::Open) {
          auto c = std::make_shared<Conn>();
          c->server_ = this;
          for (const auto& client : ix_server->getClients()) {
            if (client.get() == &ws) c->ws_ = client;  // kept alive while a send is queued
          }
          c->id = ++connections_;
          open_[&ws] = c;
          on_open(*c);
        } else if (msg->type == ix::WebSocketMessageType::Message) {
          if (auto it = open_.find(&ws); it != open_.end()) on_text(*it->second, msg->str);
        } else if (msg->type == ix::WebSocketMessageType::Close) {
          if (auto it = open_.find(&ws); it != open_.end()) {
            it->second->ws_.reset();
            open_.erase(it);
          }
        }
      });

  auto [ok, error] = server_->listen();
  if (!ok) return false;
  port_ = server_->getPort();
  server_->start();
  return true;
}

std::string Server::url() const { return "ws://127.0.0.1:" + std::to_string(port_); }

void Server::set_hook(Hook hook) {
  std::scoped_lock const lock(m_);
  hook_ = std::move(hook);
}

void Server::send(const json& commands) { send_text(commands.dump()); }

void Server::send_text(const std::string& text) {
  std::scoped_lock const lock(m_);
  for (auto& [ws, c] : open_) c->send_text(text);
}

void Server::give(std::vector<Item> items) {
  std::scoped_lock const lock(m_);
  auto from = static_cast<int64_t>(room_.items.size());
  for (auto& i : items) {
    i.index = static_cast<int64_t>(room_.items.size());
    room_.items.push_back(i);
  }

  auto packet = json::array({received_items(from)});
  for (auto& [ws, c] : open_) c->send(packet);
}

void Server::drop() {
  std::scoped_lock const lock(m_);
  for (auto& [ws, c] : open_) c->close();
}

void Server::stop() {
  wait_until_sent();  // what a test sent before stopping still reaches the client

  std::unique_ptr<ix::WebSocketServer> s;
  {
    std::scoped_lock const lock(m_);
    s = std::move(server_);
  }
  if (s) s->stop();  // joins the connection threads, which take the lock

  std::scoped_lock const lock(m_);
  for (auto& [ws, c] : open_) c->ws_.reset();
  open_.clear();
}

void Server::start() {
  std::scoped_lock const lock(m_);
  if (server_) return;
  for (int attempt = 0; attempt < 50; ++attempt) {
    if (listen()) return;
    // NOLINTNEXTLINE(bugprone-unsafe-functions) -- the OS frees the port when it likes
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
  }
  throw std::runtime_error("fake server: can't listen again on port " + std::to_string(port_));
}

std::vector<json> Server::commands(const std::string& cmd) const {
  std::scoped_lock const lock(m_);
  std::vector<json> out;
  for (const auto& c : log_) {
    if (cmd.empty() || c.value("cmd", std::string()) == cmd) out.push_back(c);
  }
  return out;
}

size_t Server::count(const std::string& cmd) const {
  std::scoped_lock const lock(m_);
  return static_cast<size_t>(std::ranges::count_if(
      log_, [&](const json& c) { return c.value("cmd", std::string()) == cmd; }));
}

int Server::connections() const {
  std::scoped_lock const lock(m_);
  return connections_;
}

int Server::open_connections() const {
  std::scoped_lock const lock(m_);
  return static_cast<int>(open_.size());
}

json Server::item_json(const Item& i) {
  return {{"item", i.item},
          {"location", i.location},
          {"player", i.player},
          {"flags", i.flags},
          {"class", "NetworkItem"}};
}

json Server::received_items(int64_t index) const {
  json items = json::array();
  for (auto k = static_cast<size_t>(index); k < room_.items.size(); ++k) {
    items.push_back(item_json(room_.items[k]));
  }
  return {{"cmd", "ReceivedItems"}, {"index", index}, {"items", items}};
}

json Server::room_info() const {
  json version = {{"major", 0}, {"minor", 6}, {"build", 8}, {"class", "Version"}};
  json games = json::array();
  json checksums = json::object();
  for (const auto& [slot, game] : room_.games) {
    games.push_back(game);
    checksums[game] = "checksum-" + game;
  }

  return {{"cmd", "RoomInfo"},
          {"version", version},
          {"generator_version", version},
          {"tags", {"AP"}},
          {"password", false},
          {"permissions", {{"release", 2}, {"collect", 2}, {"remaining", 2}}},
          {"hint_cost", 10},
          {"location_check_points", 1},
          {"games", games},
          {"datapackage_checksums", checksums},
          {"seed_name", room_.seed},
          {"time", 1.0}};
}

void Server::on_open(Conn& c) const { c.send(json::array({room_info()})); }

void Server::on_text(Conn& c, const std::string& text) {
  auto packet = json::parse(text, nullptr, false);
  if (!packet.is_array()) return;

  for (auto command : packet) {
    if (!command.is_object()) continue;
    command["conn"] = c.id;
    log_.push_back(command);
    if (hook_ && hook_(c, command)) continue;
    answer(c, command);
  }
}

void Server::answer(Conn& c, const json& command) {
  auto cmd = command.value("cmd", std::string());
  auto& r = room_;
  if (cmd == "Connect") {
    if (command.value("name", std::string()) != r.slot_name) {
      c.send(json::array({{{"cmd", "ConnectionRefused"}, {"errors", {"InvalidSlot"}}}}));
      return;
    }

    json players = json::array();
    json slot_info = json::object();
    for (const auto& [slot, name] : r.players) {
      players.push_back({{"team", r.team},
                         {"slot", slot},
                         {"alias", name},
                         {"name", name},
                         {"class", "NetworkPlayer"}});
      slot_info[std::to_string(slot)] = {{"name", name},
                                         {"game", r.games[slot]},
                                         {"type", 1},
                                         {"group_members", json::array()},
                                         {"class", "NetworkSlot"}};
    }

    json missing = json::array();
    json checked = json::array();
    for (const auto& [id, p] : r.locations)
      (r.checked.contains(id) ? checked : missing).push_back(id);

    json const connected = {{"cmd", "Connected"},
                            {"team", r.team},
                            {"slot", r.slot},
                            {"players", players},
                            {"missing_locations", missing},
                            {"checked_locations", checked},
                            {"slot_data", json::object()},
                            {"slot_info", slot_info},
                            {"hint_points", 0}};

    json reply = json::array({connected});
    if (!r.items.empty()) {
      if (r.split_connected) {
        c.send(reply);
        reply = json::array();
      }
      reply.push_back(received_items(0));
    }
    c.send(reply);
  } else if (cmd == "LocationChecks") {
    auto from = static_cast<int64_t>(r.items.size());
    json now_checked = json::array();
    for (const auto& id : command.value("locations", std::vector<int64_t>{})) {
      auto it = r.locations.find(id);
      if (it == r.locations.end() || !r.checked.insert(id).second) continue;
      now_checked.push_back(id);
      if (it->second.receiver == r.slot) {
        r.items.push_back({.index = static_cast<int64_t>(r.items.size()),
                           .item = it->second.item,
                           .location = id,
                           .player = r.slot,
                           .flags = it->second.flags});
      }
    }

    json reply = json::array();
    if (std::cmp_greater(r.items.size(), from)) reply.push_back(received_items(from));
    if (!now_checked.empty()) {
      reply.push_back({{"cmd", "RoomUpdate"}, {"checked_locations", now_checked}});
    }
    if (!reply.empty()) c.send(reply);
  } else if (cmd == "LocationScouts") {
    json locations = json::array();
    for (const auto& id : command.value("locations", std::vector<int64_t>{})) {
      auto it = r.locations.find(id);
      if (it == r.locations.end()) continue;
      locations.push_back({{"item", it->second.item},
                           {"location", id},
                           {"player", it->second.receiver},
                           {"flags", it->second.flags},
                           {"class", "NetworkItem"}});
    }
    c.send(json::array({{{"cmd", "LocationInfo"}, {"locations", locations}}}));
  } else if (cmd == "Sync") {
    c.send(json::array({received_items(0)}));
  } else if (cmd == "Get") {
    json reply = command;
    reply.erase("conn");
    reply["cmd"] = "Retrieved";

    json keys = json::object();
    for (const auto& k : command.value("keys", std::vector<std::string>{})) {
      auto it = r.storage.find(k);
      if (it != r.storage.end()) {
        keys[k] = it->second;
      } else {
        keys[k] = k.starts_with("_read_hints_") ? json::array() : json();
      }
    }

    reply["keys"] = keys;
    c.send(json::array({reply}));
  } else if (cmd == "Set") {
    auto key = command.value("key", std::string());
    json original = r.storage.contains(key) ? r.storage[key] : command.value("default", json());
    json value = original;
    for (const auto& op : command.value("operations", json::array())) {
      if (op.value("operation", std::string()) == "replace") value = op.value("value", json());
    }
    r.storage[key] = value;

    if (command.value("want_reply", false)) {
      c.send(json::array(
          {{{"cmd", "SetReply"}, {"key", key}, {"value", value}, {"original_value", original}}}));
    }
  } else if (cmd == "StatusUpdate") {
    r.goal_status = command.value("status", 0);
  } else if (cmd == "GetDataPackage") {
    json games = json::object();
    for (const auto& game : command.value("games", std::vector<std::string>{})) {
      json items = json::object();
      json locations = json::object();
      if (game == r.game) {
        for (const auto& [id, p] : r.locations) {
          locations["Location " + std::to_string(id)] = id;
          items["Item " + std::to_string(p.item)] = p.item;
        }
        for (const auto& i : r.items) items["Item " + std::to_string(i.item)] = i.item;
      }
      games[game] = {{"item_name_to_id", items},
                     {"location_name_to_id", locations},
                     {"checksum", "checksum-" + game}};
    }
    c.send(json::array({{{"cmd", "DataPackage"}, {"data", {{"games", games}}}}}));
  }
  // SetNotify, Say, Bounce, ConnectUpdate: nothing to answer here
}

bool wait_until(const std::function<bool()>& pred, std::chrono::milliseconds timeout) {
  auto end = std::chrono::steady_clock::now() + timeout;
  while (!pred()) {
    if (std::chrono::steady_clock::now() >= end) return false;
    // NOLINTNEXTLINE(bugprone-unsafe-functions) -- the poll: its predicates signal nothing
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  return true;
}

}  // namespace fake
