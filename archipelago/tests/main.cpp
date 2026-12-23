// Runs every registered test, or those whose name contains one of the arguments.
#include <chrono>
#include <cstdio>
#include <cstring>
#include <span>

#include "check.hpp"

int main(int argc, char** argv) {
  std::setvbuf(stdout, nullptr, _IONBF, 0);
  int failed_tests = 0;
  int run = 0;
  std::span<char*> const args(argv, static_cast<size_t>(argc));
  for (auto& t : gml_archipelago_test::tests()) {
    bool wanted = args.size() < 2;
    for (const char* arg : args.subspan(1))
      wanted = wanted || (std::strstr(t.name, arg) != nullptr);
    if (!wanted) continue;
    ++run;
    int const before = gml_archipelago_test::failures();
    auto start = std::chrono::steady_clock::now();
    t.fn();
    auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                  std::chrono::steady_clock::now() - start)
                  .count();
    bool const ok = gml_archipelago_test::failures() == before;
    failed_tests += ok ? 0 : 1;
    if (ms >= 100) {
      std::printf("%s %s (%lld ms)\n", ok ? "ok  " : "FAIL", t.name, static_cast<long long>(ms));
    } else {
      std::printf("%s %s\n", ok ? "ok  " : "FAIL", t.name);
    }
  }
  std::printf("%d tests, %d failed\n", run, failed_tests);
  return (failed_tests != 0) || run == 0 ? 1 : 0;
}
