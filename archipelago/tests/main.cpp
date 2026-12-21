#include "check.hpp"

int main() {
  int failed_tests = 0;
  for (auto& t : apc_test::tests()) {
    int before = apc_test::failures();
    t.fn();
    bool ok = apc_test::failures() == before;
    failed_tests += ok ? 0 : 1;
    std::printf("%s %s\n", ok ? "ok  " : "FAIL", t.name);
  }
  std::printf("%zu tests, %d failed\n", apc_test::tests().size(), failed_tests);
  return failed_tests ? 1 : 0;
}
