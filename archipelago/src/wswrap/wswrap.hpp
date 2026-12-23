// wswrap's interface (https://github.com/black-sliver/wswrap, the socket layer apclientpp is
// written against) implemented over IXWebSocket, so apclientpp needs neither websocketpp, asio
// nor OpenSSL. Found first on the include path, it stands in for the real wswrap.hpp.
//
// Threads: IXWebSocket runs each socket on its own thread, which also answers the server's pings.
// Its callbacks only queue events here; poll() (called from apclientpp's poll()) hands them to
// apclientpp on the calling thread, so apclientpp stays single-threaded as it expects.
#pragma once

// NOLINTNEXTLINE(bugprone-reserved-identifier,readability-identifier-naming) -- apclientpp tests it
#define _WSWRAP_HPP
#define WSWRAP_VERSION 10300  // the wswrap API this matches: wss, cert store, error text

#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <utility>

#include <ixwebsocket/IXNetSystem.h>
#include <ixwebsocket/IXWebSocket.h>

namespace wswrap {

// Called (from IXWebSocket's thread) whenever an event is queued, so the thread that polls can
// wake up. Per thread: the polling thread sets it before it creates a socket (it is copied at
// construction), so several clients each wake their own thread.
inline std::function<void()>& wakeup_hook() {
  thread_local std::function<void()> hook;
  return hook;
}

// Told (on the polling thread) what the server agreed to when a socket opens: its
// Sec-WebSocket-Extensions header, e.g. "permessage-deflate; client_max_window_bits=11".
inline std::function<void(const std::string&)>& open_info_hook() {
  thread_local std::function<void(const std::string&)> hook;
  return hook;
}

// Asked (on the polling thread) about each message before apclientpp sees it: false drops the
// message.
inline std::function<bool(const std::string&)>& message_check_hook() {
  thread_local std::function<bool(const std::string&)> hook;
  return hook;
}

class WS final {
 public:
  // NOLINTBEGIN(readability-identifier-naming) -- wswrap's interface: apclientpp uses these names
  using onopen_handler = std::function<void(void)>;
  using onclose_handler = std::function<void(void)>;
  using onerror_handler = std::function<void(void)>;
  using onerror_ex_handler = std::function<void(const std::string&)>;
  using onmessage_handler = std::function<void(const std::string&)>;
  // NOLINTEND(readability-identifier-naming)

  // cert_store: a PEM bundle path, "SYSTEM" (the Windows root store), or "NONE" (no checks).
  WS(const std::string& uri, onopen_handler hopen, onclose_handler hclose,
     onmessage_handler hmessage, onerror_ex_handler herror = nullptr,
     const std::string& cert_store = "")
      : shared_(std::make_shared<Shared>()),
        hopen_(std::move(hopen)),
        hclose_(std::move(hclose)),
        hmessage_(std::move(hmessage)),
        herror_(std::move(herror)),
        open_info_(open_info_hook()),
        message_check_(message_check_hook()) {
    ix::initNetSystem();
    shared_->wakeup = wakeup_hook();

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
          ev.kind = Event::Kind::Open;
          if (auto it = msg->openInfo.headers.find("Sec-WebSocket-Extensions");
              it != msg->openInfo.headers.end()) {
            ev.text = it->second;
          }
          break;
        case ix::WebSocketMessageType::Message:
          ev.kind = Event::Kind::Message;
          ev.text = msg->str;
          break;
        case ix::WebSocketMessageType::Close:
          ev.kind = Event::Kind::Close;
          break;
        case ix::WebSocketMessageType::Error:
          ev.kind = Event::Kind::Error;
          ev.text = msg->errorInfo.reason;
          break;
        default:
          return;  // ping/pong/fragments are IXWebSocket's business
      }

      {
        std::scoped_lock const lock(shared->mutex);
        shared->events.push_back(std::move(ev));
      }
      if (shared->wakeup) shared->wakeup();
    });

    ws_.start();
  }

  ~WS() {
    ws_.stop();  // joins IXWebSocket's thread; never called from it
    ix::uninitNetSystem();
  }

  WS(const WS&) = delete;
  WS& operator=(const WS&) = delete;

  static unsigned long get_ok_connect_interval() { return 0; }

  // apclientpp defines WSWRAP_SEND_EXCEPTIONS: sends throw on failure.
  void send(const std::string& data) { send_text(data); }
  void send_text(const std::string& data) {
    if (!ws_.sendText(data).success) throw std::runtime_error("websocket send failed");
  }
  void send_binary(const std::string& data) {
    if (!ws_.sendBinary(data).success) throw std::runtime_error("websocket send failed");
  }

  // Hands queued events to the handlers on this thread. Like wswrap, a failed connection
  // reports an error and then a close.
  bool poll() {
    std::deque<Event> events;
    {
      std::scoped_lock const lock(shared_->mutex);
      events.swap(shared_->events);
    }

    for (auto& ev : events) {
      if (closed_) break;
      switch (ev.kind) {
        case Event::Kind::Open:
          open_ = true;
          if (open_info_) open_info_(ev.text);
          if (hopen_) hopen_();
          break;
        case Event::Kind::Message:
          if (message_check_ && !message_check_(ev.text)) break;
          if (hmessage_) hmessage_(ev.text);
          break;
        case Event::Kind::Error:
          if (herror_) herror_(ev.text);
          if (!open_) close();
          break;
        case Event::Kind::Close:
          close();
          break;
      }
    }

    return !events.empty();
  }

  size_t run() { return poll() ? 1 : 0; }
  void stop() { ws_.close(); }

 private:
  struct Event {
    enum class Kind { Open, Message, Close, Error } kind = Kind::Open;
    std::string text;
  };
  struct Shared {
    std::mutex mutex;
    std::deque<Event> events;
    std::function<void()> wakeup;
  };

  void close() {
    closed_ = true;
    if (hclose_) hclose_();
  }

  std::shared_ptr<Shared> shared_;
  onopen_handler hopen_;
  onclose_handler hclose_;
  onmessage_handler hmessage_;
  onerror_ex_handler herror_;
  std::function<void(const std::string&)> open_info_;
  std::function<bool(const std::string&)> message_check_;
  bool open_ = false;
  bool closed_ = false;
  ix::WebSocket ws_;  // last: destroyed (and its thread stopped) first
};

}  // namespace wswrap
