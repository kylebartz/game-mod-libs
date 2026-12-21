// A minimal test harness: TEST(name) { CHECK(cond); }, run by main.cpp.
#pragma once

#include <cstdio>
#include <functional>
#include <vector>

namespace apc_test {

struct Test {
  const char* name;
  std::function<void()> fn;
};
inline std::vector<Test>& tests() {
  static std::vector<Test> all;
  return all;
}
inline int& failures() {
  static int n = 0;
  return n;
}
struct Register {
  Register(const char* name, std::function<void()> fn) { tests().push_back({name, std::move(fn)}); }
};

}  // namespace apc_test

#define APC_CAT2(a, b) a##b
#define APC_CAT(a, b) APC_CAT2(a, b)
#define TEST(name)                                                   \
  static void name();                                                \
  static ::apc_test::Register APC_CAT(register_, name)(#name, name); \
  static void name()
#define CHECK(cond)                                                          \
  do {                                                                       \
    if (!(cond)) {                                                           \
      std::printf("  %s:%d: CHECK(%s) failed\n", __FILE__, __LINE__, #cond); \
      ++::apc_test::failures();                                              \
    }                                                                        \
  } while (0)
