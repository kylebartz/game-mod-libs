// gml/mod.hpp's std::format-style logging (GML_MOD_FORMAT): what reaches the host's log and a
// command's reply, and which format strings are refused. Portable: runs natively and on Windows.
#define GML_MOD_FORMAT
#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

#include <gml/mod.h>
#include <gml/mod.hpp>

namespace {

int failures = 0;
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
std::vector<Line> logged;
std::string replied;

gml_mod_host fake_host() {
  gml_mod_host raw{};
  raw.abi_version = GML_MOD_ABI_VERSION;
  raw.log = [](void* /*ctx*/, gml_mod_log_level level, const char* message) {
    logged.push_back({.level = level, .text = message});
  };
  return raw;
}

// Printf conversions left from the printf style are refused at compile time; a lone % isn't one.
static_assert(gml::mod::detail::has_printf_conversion("count %d"));
static_assert(gml::mod::detail::has_printf_conversion("exception 0x%08lX"));
static_assert(gml::mod::detail::has_printf_conversion("%.*s"));
static_assert(gml::mod::detail::has_printf_conversion("%llu"));
static_assert(gml::mod::detail::has_printf_conversion("100%%"));
static_assert(!gml::mod::detail::has_printf_conversion("50% done"));
static_assert(!gml::mod::detail::has_printf_conversion("at 100%"));
static_assert(!gml::mod::detail::has_printf_conversion("hooked {} at {:#x}"));

}  // namespace

int main() {
  const gml_mod_host raw = fake_host();
  const gml::mod::Host host(raw);

  host.info("hooked {} at {:#x}", "Tick", std::uintptr_t{0x146922CF0});
  EXPECT(logged.size() == 1);
  EXPECT(!logged.empty() && logged.back().level == GML_MOD_LOG_INFO);
  EXPECT(!logged.empty() && logged.back().text == "hooked Tick at 0x146922cf0");

  host.error("exception {:#010X} on thread {}", 0xC0000005U, 1234UL);
  EXPECT(logged.back().level == GML_MOD_LOG_ERROR);
  EXPECT(logged.back().text == "exception 0XC0000005 on thread 1234");

  host.log(GML_MOD_LOG_WARN, "{} objects, room for {}", 3, std::string("four"));
  EXPECT(logged.back().level == GML_MOD_LOG_WARN);
  EXPECT(logged.back().text == "3 objects, room for four");

  host.info("no arguments, {{braces}} escaped, 50% done");
  EXPECT(logged.back().text == "no arguments, {braces} escaped, 50% done");

  // A line longer than kLineSize - 1 bytes is cut there.
  const std::string long_text(3000, 'x');
  host.info("{}|{}", long_text, "end");
  EXPECT(logged.back().text == std::string(gml::mod::kLineSize - 1, 'x'));
  host.info("{}", std::string(gml::mod::kLineSize - 1, 'y'));
  EXPECT(logged.back().text == std::string(gml::mod::kLineSize - 1, 'y'));

  const gml::mod::Reply reply([](void* /*ctx*/, const char* text) { replied += text; }, nullptr);
  reply.print("pong {}", 2);
  reply.print(", {}", "again");
  EXPECT(replied == "pong 2, again");

  std::printf("log_format_test: %d failed\n", failures);
  return failures != 0 ? 1 : 0;
}
