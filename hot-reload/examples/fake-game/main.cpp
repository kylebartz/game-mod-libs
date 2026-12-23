// A stand-in game for testing: loads hot-reload-host.dll the way a DLL loader would, then calls
// game_score() every 100 ms and prints the result. The sample mod hooks game_score.
//   fake-game [rounds]   (default: run until killed)
#include <windows.h>

#include <cstdio>
#include <cstdlib>
#include <span>

extern "C" __declspec(dllexport) __declspec(noinline) int game_score(int round) {
  return round * 10;
}

int main(int argc, char** argv) {
  std::span<char*> const args(argv, static_cast<size_t>(argc));
  long const rounds = args.size() > 1 ? std::strtol(args[1], nullptr, 10) : -1;

  if (LoadLibraryW(L"hot-reload-host.dll") == nullptr) {
    std::printf("cannot load hot-reload-host.dll (error %lu)\n", GetLastError());
    return 1;
  }

  // through a volatile pointer, so the compiler can't inline the call the mod hooks
  // NOLINTNEXTLINE(misc-const-correctness) -- a function has no const
  int (*const volatile score)(int) = game_score;
  for (long round = 0; rounds < 0 || round < rounds; ++round) {
    std::printf("round %ld score %d\n", round, score(static_cast<int>(round)));
    std::fflush(stdout);
    Sleep(100);
  }
  return 0;
}
