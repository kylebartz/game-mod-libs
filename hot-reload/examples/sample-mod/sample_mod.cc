// Copyright 2026 Kyle Bartz
// SPDX-License-Identifier: MIT

// Sample mod: hooks the fake game's GameScore() and adds SAMPLE_BONUS to it. Built twice with
// different bonuses, so a test can swap one build for the other and watch the game's output
// change without restarting it. Counts its calls in state that survives reloads, and answers the
// command `bonus` on the host's port.
#include <windows.h>

#include <cstdint>
#include <string_view>

#include "gml/mod.h"

namespace {

struct Counters {
  int64_t calls;  // across every generation of the mod
};

using ScoreFn = int (*)(int);
// NOLINTNEXTLINE(cppcoreguidelines-avoid-non-const-global-variables) -- a detour has no context
ScoreFn original_score;
// NOLINTNEXTLINE(cppcoreguidelines-avoid-non-const-global-variables) -- a detour has no context
Counters* counters;  // in the host's reload state

int ScoreDetour(int round) {
  ++counters->calls;
  return original_score(round) + SAMPLE_BONUS;
}

bool OnCommand(std::string_view line, const gml::mod::Reply& reply) {
  if (line != "bonus") return false;
  reply.Print("bonus {}, {} calls", SAMPLE_BONUS, counters->calls);
  return true;
}

bool OnInit(gml::mod::Host& host) {
  counters = host.State<Counters>("sample-mod.counters");
  // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast) -- GetProcAddress gives a FARPROC
  void* target = reinterpret_cast<void*>(GetProcAddress(GetModuleHandleW(nullptr), "GameScore"));
  if ((counters == nullptr) || (target == nullptr)) {
    host.Error("GameScore not found: this sample only works in fake-game.exe");
    return false;
  }

  if (!host.Hook(target, &ScoreDetour, &original_score)) return false;
  host.OnCommand(&OnCommand);
  host.Info("sample mod (bonus {}) loaded, generation {}, {} calls so far", SAMPLE_BONUS,
            host.Generation(), counters->calls);
  return true;
}

void OnShutdown() {
  // the hook is removed by the host; nothing else to undo
  gml::mod::CurrentHost().Info("sample mod (bonus {}) unloading after {} calls", SAMPLE_BONUS,
                               counters->calls);
}

}  // namespace

GML_MOD(OnInit, OnShutdown)
