// A minimal test harness: TEST(name) { CHECK(cond); }, run by main.cpp.
#pragma once

#include <cstdio>
#include <functional>
#include <vector>

namespace gml_archipelago_test {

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
  Register(const char* name, std::function<void()> fn) {
    tests().push_back({.name = name, .fn = std::move(fn)});
  }
};

}  // namespace gml_archipelago_test

#define GML_ARCHIPELAGO_CAT2(a, b) a##b
#define GML_ARCHIPELAGO_CAT(a, b) GML_ARCHIPELAGO_CAT2(a, b)
#define TEST(name)                                                                                 \
  static void name();                                                                              \
  static const ::gml_archipelago_test::Register GML_ARCHIPELAGO_CAT(register_, name)(#name, name); \
  static void name()
#define CHECK(cond)                                                          \
  do {                                                                       \
    if (!(cond)) {                                                           \
      std::printf("  %s:%d: CHECK(%s) failed\n", __FILE__, __LINE__, #cond); \
      ++::gml_archipelago_test::failures();                                  \
    }                                                                        \
  } while (0)
// Like CHECK, but ends the test when it fails: for what the rest of the test reads (an optional's
// value, an element by index).
#define REQUIRE(cond)                                                          \
  do {                                                                         \
    if (!(cond)) {                                                             \
      std::printf("  %s:%d: REQUIRE(%s) failed\n", __FILE__, __LINE__, #cond); \
      ++::gml_archipelago_test::failures();                                    \
      return;                                                                  \
    }                                                                          \
  } while (0)
