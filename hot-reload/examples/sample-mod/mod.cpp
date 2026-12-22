// Sample mod: hooks the fake game's game_score() and adds SAMPLE_BONUS to it. Built twice with
// different bonuses, so a test can swap one build for the other and watch the game's output
// change without restarting it. Counts its calls in state that survives reloads.
#include <windows.h>

#include <gml/mod.hpp>

namespace {

struct Counters {
  long calls;  // across every generation of the mod
};

using ScoreFn = int (*)(int);
ScoreFn original_score;
Counters* counters;

int score_detour(int round) {
  ++counters->calls;
  return original_score(round) + SAMPLE_BONUS;
}

bool on_init(gml::mod::Host& host) {
  counters = host.state<Counters>("sample-mod.counters");
  void* target = reinterpret_cast<void*>(GetProcAddress(GetModuleHandleW(nullptr), "game_score"));
  if (!counters || !target) {
    host.error("game_score not found: this sample only works in fake-game.exe");
    return false;
  }
  if (!host.hook(target, &score_detour, &original_score)) return false;
  host.info("sample mod (bonus %d) loaded, generation %u, %ld calls so far", SAMPLE_BONUS,
            host.generation(), counters->calls);
  return true;
}

void on_shutdown() {
  // the hook is removed by the host; nothing else to undo
  gml::mod::host().info("sample mod (bonus %d) unloading after %ld calls", SAMPLE_BONUS,
                        counters->calls);
}

}  // namespace

GML_MOD(on_init, on_shutdown)
