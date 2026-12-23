// Copyright 2026 Kyle Bartz
// SPDX-License-Identifier: MIT

// gml/mod.h's logging: what reaches the host's log and a
// command's reply, and which format strings are refused. Portable: runs natively and on Windows.
#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

#include "gml/mod.h"
#include "gml/mod_abi.h"

namespace {

// Counts into the `failures` of the function it is in.
// NOLINTNEXTLINE(cppcoreguidelines-macro-usage) -- it prints the expression and its line
#define EXPECT(cond)                                                          \
  do {                                                                        \
    if (!(cond)) {                                                            \
      std::printf("  %s:%d: EXPECT(%s) failed\n", __FILE__, __LINE__, #cond); \
      ++failures;                                                             \
    }                                                                         \
  } while (0)

struct Line {
  gml_mod_log_level level;
  std::string text;
};
// A host whose log is `logged`, which its ctx points to.
gml_mod_host FakeHost(std::vector<Line>* logged) {
  gml_mod_host raw{};
  raw.abi_version = GML_MOD_ABI_VERSION;
  raw.ctx = logged;
  raw.log = [](void* ctx, gml_mod_log_level level, const char* message) {
    static_cast<std::vector<Line>*>(ctx)->push_back({.level = level, .text = message});
  };
  return raw;
}

// Printf conversions (std::format would print them as they are) are refused at compile time; a
// lone % isn't one.
static_assert(gml::mod::detail::HasPrintfConversion("count %d"));
static_assert(gml::mod::detail::HasPrintfConversion("exception 0x%08lX"));
static_assert(gml::mod::detail::HasPrintfConversion("%.*s"));
static_assert(gml::mod::detail::HasPrintfConversion("%llu"));
static_assert(gml::mod::detail::HasPrintfConversion("100%%"));
static_assert(!gml::mod::detail::HasPrintfConversion("50% done"));
static_assert(!gml::mod::detail::HasPrintfConversion("at 100%"));
static_assert(!gml::mod::detail::HasPrintfConversion("hooked {} at {:#x}"));

}  // namespace

int main() {
  int failures = 0;
  std::vector<Line> logged;
  const gml_mod_host raw = FakeHost(&logged);
  const gml::mod::Host host(raw);

  host.Info("hooked {} at {:#x}", "Tick", uintptr_t{0x146922CF0});
  EXPECT(logged.size() == 1);
  EXPECT(!logged.empty() && logged.back().level == GML_MOD_LOG_INFO);
  EXPECT(!logged.empty() && logged.back().text == "hooked Tick at 0x146922cf0");

  host.Error("exception {:#010X} on thread {}", 0xC0000005U, 1234UL);
  EXPECT(logged.back().level == GML_MOD_LOG_ERROR);
  EXPECT(logged.back().text == "exception 0XC0000005 on thread 1234");

  host.Log(GML_MOD_LOG_WARN, "{} objects, room for {}", 3, std::string("four"));
  EXPECT(logged.back().level == GML_MOD_LOG_WARN);
  EXPECT(logged.back().text == "3 objects, room for four");

  host.Info("no arguments, {{braces}} escaped, 50% done");
  EXPECT(logged.back().text == "no arguments, {braces} escaped, 50% done");

  // A line longer than kLineSize - 1 bytes is cut there.
  const std::string long_text(3000, 'x');
  host.Info("{}|{}", long_text, "end");
  EXPECT(logged.back().text == std::string(gml::mod::kLineSize - 1, 'x'));
  host.Info("{}", std::string(gml::mod::kLineSize - 1, 'y'));
  EXPECT(logged.back().text == std::string(gml::mod::kLineSize - 1, 'y'));

  std::string replied;
  const gml::mod::Reply reply(
      [](void* ctx, const char* text) { *static_cast<std::string*>(ctx) += text; }, &replied);
  reply.Print("pong {}", 2);
  reply.Print(", {}", "again");
  EXPECT(replied == "pong 2, again");

  std::printf("log_format_test: %d failed\n", failures);
  return failures != 0 ? 1 : 0;
}
