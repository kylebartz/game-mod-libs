// Copyright 2026 Kyle Bartz
// SPDX-License-Identifier: MIT

#ifndef ARCHIPELAGO_TESTS_CLIENT_TEST_ACCESS_H_
#define ARCHIPELAGO_TESTS_CLIENT_TEST_ACCESS_H_

#include <functional>
#include <utility>

#include "gml/archipelago/client.h"

namespace gml::archipelago {

struct ClientTestAccess {
  using Operation = Client::Operation;
  static Client WithFaults(Config config, std::function<void(Operation)> before_operation) {
    return {std::move(config), std::move(before_operation)};
  }
};

}  // namespace gml::archipelago

#endif  // ARCHIPELAGO_TESTS_CLIENT_TEST_ACCESS_H_
