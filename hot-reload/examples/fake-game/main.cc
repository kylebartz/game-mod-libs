// Copyright 2026 Kyle Bartz
// SPDX-License-Identifier: MIT

// A stand-in game for testing: loads hot-reload-host.dll the way a DLL loader would, then calls
// GameScore() every 100 ms and prints the result. The sample mod hooks GameScore.
//   fake-game [rounds]   (default: run until killed)
#include <windows.h>

#include <charconv>
#include <cinttypes>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <span>
#include <string_view>

extern "C" __declspec(dllexport) __declspec(noinline) int GameScore(int round) {
  return round * 10;
}

int main(int argc, char** argv) {
  std::span<char*> const args(argv, static_cast<size_t>(argc));
  int64_t rounds = -1;
  if (args.size() > 1) {
    std::string_view const text = args[1];
    std::from_chars(std::to_address(text.begin()), std::to_address(text.end()), rounds);
  }

  if (LoadLibraryW(L"hot-reload-host.dll") == nullptr) {
    std::printf("cannot load hot-reload-host.dll (error %lu)\n", GetLastError());
    return 1;
  }

  // through a volatile pointer, so the compiler can't inline the call the mod hooks
  // NOLINTNEXTLINE(misc-const-correctness) -- a function has no const
  int (*const volatile score)(int) = GameScore;
  for (int64_t round = 0; rounds < 0 || round < rounds; ++round) {
    std::printf("round %" PRId64 " score %d\n", round, score(static_cast<int>(round)));
    std::fflush(stdout);
    Sleep(100);
  }
  return 0;
}
