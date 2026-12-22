#include "check.hpp"

int main() {
  int failed_tests = 0;
  for (auto& t : gml_archipelago_test::tests()) {
    int before = gml_archipelago_test::failures();
    t.fn();
    bool ok = gml_archipelago_test::failures() == before;
    failed_tests += ok ? 0 : 1;
    std::printf("%s %s\n", ok ? "ok  " : "FAIL", t.name);
  }
  std::printf("%zu tests, %d failed\n", gml_archipelago_test::tests().size(), failed_tests);
  return failed_tests ? 1 : 0;
}
