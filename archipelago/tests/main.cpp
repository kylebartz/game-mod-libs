// Runs every registered test, or those whose name contains one of the arguments.
#include <chrono>
#include <cstdio>
#include <cstring>

#include "check.hpp"

int main(int argc, char** argv) {
  std::setvbuf(stdout, nullptr, _IONBF, 0);
  int failed_tests = 0, run = 0;
  for (auto& t : gml_archipelago_test::tests()) {
    bool wanted = argc < 2;
    for (int i = 1; i < argc; ++i) wanted = wanted || std::strstr(t.name, argv[i]);
    if (!wanted) continue;
    ++run;
    int before = gml_archipelago_test::failures();
    auto start = std::chrono::steady_clock::now();
    t.fn();
    auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                  std::chrono::steady_clock::now() - start)
                  .count();
    bool ok = gml_archipelago_test::failures() == before;
    failed_tests += ok ? 0 : 1;
    if (ms >= 100) {
      std::printf("%s %s (%lld ms)\n", ok ? "ok  " : "FAIL", t.name, static_cast<long long>(ms));
    } else {
      std::printf("%s %s\n", ok ? "ok  " : "FAIL", t.name);
    }
  }
  std::printf("%d tests, %d failed\n", run, failed_tests);
  return failed_tests || run == 0 ? 1 : 0;
}
