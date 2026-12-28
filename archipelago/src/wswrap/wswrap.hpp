// Copyright 2026 Kyle Bartz
// SPDX-License-Identifier: MIT

// wswrap's interface (https://github.com/black-sliver/wswrap, the socket layer apclientpp is
// written against) implemented over IXWebSocket, so apclientpp needs neither websocketpp, asio
// nor OpenSSL. Found first on the include path, it stands in for the real wswrap.hpp.
//
// Threads: IXWebSocket runs each socket on its own thread, which also answers the server's pings.
// Its callbacks only queue events here; poll() (called from apclientpp's poll()) hands them to
// apclientpp on the calling thread, so apclientpp stays single-threaded as it expects.
// The guard is wswrap's own name, which apclientpp tests to know wswrap is in.
// NOLINTNEXTLINE(bugprone-reserved-identifier,readability-identifier-naming) -- wswrap's guard
#ifndef _WSWRAP_HPP
// NOLINTNEXTLINE(bugprone-reserved-identifier,readability-identifier-naming) -- wswrap's guard
#define _WSWRAP_HPP
// The wswrap API this matches (wss, cert store, error text), which apclientpp tests.
// NOLINTNEXTLINE(cppcoreguidelines-macro-usage) -- apclientpp reads it in #if
#define WSWRAP_VERSION 10300

#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <utility>

#include "ixwebsocket/IXWebSocket.h"

#include "gml/archipelago/net_system.h"

namespace wswrap {

// What a socket tells the thread that polls it, besides apclientpp's handlers. Per thread: the
// polling thread sets CurrentObserver() before it creates a socket (the socket keeps it), so
// several clients each hear from their own sockets.
class Observer {
 public:
  // From IXWebSocket's thread, whenever an event is queued, so the polling thread can wake up.
  virtual void Wakeup() = 0;
  // On the polling thread when a socket opens: what the server agreed to, its
  // Sec-WebSocket-Extensions header (e.g. "permessage-deflate; client_max_window_bits=11").
  virtual void Opened(const std::string& extensions) = 0;
  // On the polling thread, about each message before apclientpp sees it: false drops it.
  virtual bool Accept(const std::string& message) = 0;

  virtual ~Observer() = default;

 protected:
  Observer() = default;
  Observer(const Observer&) = default;
  Observer& operator=(const Observer&) = default;
  Observer(Observer&&) = default;
  Observer& operator=(Observer&&) = default;
};

inline Observer*& CurrentObserver() {
  // NOLINTNEXTLINE(misc-const-correctness) -- set through the reference this returns
  thread_local Observer* observer = nullptr;
  return observer;
}

class WS final {
 public:
  // wswrap's interface, by its names: apclientpp uses them.
  // NOLINTNEXTLINE(readability-identifier-naming) -- wswrap's name, which apclientpp uses
  using onopen_handler = std::function<void(void)>;
  // NOLINTNEXTLINE(readability-identifier-naming) -- wswrap's name, which apclientpp uses
  using onclose_handler = std::function<void(void)>;
  // NOLINTNEXTLINE(readability-identifier-naming) -- wswrap's name, which apclientpp uses
  using onerror_handler = std::function<void(void)>;
  // NOLINTNEXTLINE(readability-identifier-naming) -- wswrap's name, which apclientpp uses
  using onerror_ex_handler = std::function<void(const std::string&)>;
  // NOLINTNEXTLINE(readability-identifier-naming) -- wswrap's name, which apclientpp uses
  using onmessage_handler = std::function<void(const std::string&)>;

  // cert_store: a PEM bundle path, "SYSTEM" (the Windows root store), or "NONE" (no checks).
  WS(const std::string& uri, onopen_handler hopen, onclose_handler hclose,
     onmessage_handler hmessage, onerror_ex_handler herror = nullptr,
     const std::string& cert_store = "")
      : shared_(std::make_shared<Shared>()),
        hopen_(std::move(hopen)),
        hclose_(std::move(hclose)),
        hmessage_(std::move(hmessage)),
        herror_(std::move(herror)) {
    shared_->observer = CurrentObserver();

    ws_.setUrl(uri);
    ws_.disableAutomaticReconnection();  // apclientpp reconnects (and alternates ws/wss)
    ws_.enablePerMessageDeflate();
    ws_.setPingInterval(25);
    ws_.setHandshakeTimeout(10);
    ws_.setMaxMessageSize(64ULL << 20);
    if (uri.starts_with("wss://")) {
      ix::SocketTLSOptions tls;
      tls.caFile = cert_store.empty() ? "SYSTEM" : cert_store;
      ws_.setTLSOptions(tls);
    }

    std::weak_ptr<Shared> const weak = shared_;
    ws_.setOnMessageCallback([weak](const ix::WebSocketMessagePtr& msg) {
      auto shared = weak.lock();
      if (!shared) return;

      Event ev;
      switch (msg->type) {
        case ix::WebSocketMessageType::Open:
          ev.kind = Event::Kind::kOpen;
          if (auto it = msg->openInfo.headers.find("Sec-WebSocket-Extensions");
              it != msg->openInfo.headers.end()) {
            ev.text = it->second;
          }
          break;
        case ix::WebSocketMessageType::Message:
          ev.kind = Event::Kind::kMessage;
          ev.text = msg->str;
          break;
        case ix::WebSocketMessageType::Close:
          ev.kind = Event::Kind::kClose;
          break;
        case ix::WebSocketMessageType::Error:
          ev.kind = Event::Kind::kError;
          ev.text = msg->errorInfo.reason;
          break;
        default:
          return;  // ping/pong/fragments are IXWebSocket's business
      }

      {
        std::scoped_lock const lock(shared->mutex);
        shared->events.push_back(std::move(ev));
      }
      if (shared->observer != nullptr) shared->observer->Wakeup();
    });

    ws_.start();
  }

  ~WS() {
    ws_.stop();  // joins IXWebSocket's thread; never called from it
  }

  WS(const WS&) = delete;
  WS& operator=(const WS&) = delete;

  // wswrap's interface, by its names: apclientpp calls them. unsigned long is the type apclientpp
  // declares for the interval.
  // NOLINTNEXTLINE(readability-identifier-naming,google-runtime-int,runtime/int) -- apclientpp's
  static unsigned long get_ok_connect_interval() { return 0; }

  // apclientpp defines WSWRAP_SEND_EXCEPTIONS: sends throw on failure.
  // NOLINTNEXTLINE(readability-identifier-naming) -- wswrap's name, which apclientpp calls
  void send(const std::string& data) {
    if (!ws_.sendText(data).success) throw std::runtime_error("websocket send failed");
  }

  // Hands queued events to the handlers on this thread. Like wswrap, a failed connection
  // reports an error and then a close.
  // NOLINTNEXTLINE(readability-identifier-naming) -- wswrap's name, which apclientpp calls
  bool poll() {
    std::deque<Event> events;
    {
      std::scoped_lock const lock(shared_->mutex);
      events.swap(shared_->events);
    }

    for (auto& ev : events) {
      if (closed_) break;
      switch (ev.kind) {
        case Event::Kind::kOpen:
          open_ = true;
          if (shared_->observer != nullptr) shared_->observer->Opened(ev.text);
          if (hopen_) hopen_();
          break;
        case Event::Kind::kMessage:
          if (shared_->observer != nullptr && !shared_->observer->Accept(ev.text)) break;
          if (hmessage_) hmessage_(ev.text);
          break;
        case Event::Kind::kError:
          if (herror_) herror_(ev.text);
          if (!open_) Close();
          break;
        case Event::Kind::kClose:
          Close();
          break;
      }
    }

    return !events.empty();
  }

 private:
  struct Event {
    enum class Kind : uint8_t { kOpen, kMessage, kClose, kError } kind = Kind::kOpen;
    std::string text;
  };
  struct Shared {
    std::mutex mutex;
    std::deque<Event> events;
    Observer* observer = nullptr;  // set before IXWebSocket's thread starts
  };

  void Close() {
    closed_ = true;
    if (hclose_) hclose_();
  }

  gml::archipelago::NetSystemUse net_;  // first: released after the socket
  std::shared_ptr<Shared> shared_;
  onopen_handler hopen_;
  onclose_handler hclose_;
  onmessage_handler hmessage_;
  onerror_ex_handler herror_;
  bool open_ = false;
  bool closed_ = false;
  ix::WebSocket ws_;  // last: destroyed (and its thread stopped) first
};

}  // namespace wswrap

#endif  // _WSWRAP_HPP
