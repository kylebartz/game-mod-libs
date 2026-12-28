// Copyright 2026 Kyle Bartz
// SPDX-License-Identifier: MIT

// IXWebSocket's network state is process-wide: Winsock on Windows, and Mbed TLS's PSA crypto
// state, which ix::uninitNetSystem() frees (IXNetSystem.cpp). Every session's socket and the fake
// server share it, so it is set up for the first user and released after the last. Internal.
#ifndef ARCHIPELAGO_INTERNAL_GML_ARCHIPELAGO_NET_SYSTEM_H_
#define ARCHIPELAGO_INTERNAL_GML_ARCHIPELAGO_NET_SYSTEM_H_

namespace gml::archipelago {

// Held for as long as its owner has a socket: construct it before the socket, destroy it after.
class NetSystemUse {
 public:
  NetSystemUse();   // the first user calls ix::initNetSystem(); a failed one isn't counted
  ~NetSystemUse();  // the last calls ix::uninitNetSystem()
  NetSystemUse(const NetSystemUse&) = delete;
  NetSystemUse& operator=(const NetSystemUse&) = delete;

 private:
  bool counted_ = false;
};

}  // namespace gml::archipelago

#endif  // ARCHIPELAGO_INTERNAL_GML_ARCHIPELAGO_NET_SYSTEM_H_
