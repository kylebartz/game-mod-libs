// C++ conveniences over gml/mod.h. Header-only; the ABI is still the C one.
//
// Log lines and replies are printf-style by default (C++17), checked against their arguments by
// clang and GCC. Define GML_MOD_FORMAT for the whole mod (C++20) to make them std::format-style,
// checked at compile time by every compiler: host.info("hooked {} at {:#x}", name, address).
// The two styles don't mix in one mod: every file of it includes this header the same way.
#pragma once

#include <array>
#include <cstdarg>
#include <cstddef>
#include <cstdio>
#include <string_view>
#include <type_traits>

#include "mod.h"

#ifdef GML_MOD_FORMAT
#include <version>
#if !defined(__cpp_lib_format) || __cpp_lib_format < 202207L
#error "GML_MOD_FORMAT needs std::format_string: C++20 and a standard library from 2022 on"
#endif
#include <format>
#include <string>
#endif

// The printf-style members' format check (clang, GCC): the format is argument `fmt` and its
// arguments start at `first`, counting `this` as 1.
#if defined(__clang__) || defined(__GNUC__)
#define GML_MOD_PRINTF(fmt, first) __attribute__((format(printf, fmt, first)))
#else
#define GML_MOD_PRINTF(fmt, first)
#endif

// Define a mod's entry points:
//   GML_MOD(on_init, on_shutdown)
// with  bool on_init(gml::mod::Host& host)  and  void on_shutdown().
#define GML_MOD(init_fn, shutdown_fn)                                   \
  extern "C" GML_MOD_EXPORT int gml_mod_init(const gml_mod_host* raw) { \
    if (!raw || raw->abi_version != GML_MOD_ABI_VERSION) return -1;     \
    ::gml::mod::detail::instance = ::gml::mod::Host(*raw);              \
    return init_fn(::gml::mod::host()) ? 0 : 1;                         \
  }                                                                     \
  extern "C" GML_MOD_EXPORT void gml_mod_shutdown(void) { shutdown_fn(); }

namespace gml::mod {

// The longest log line or reply part, in bytes with its NUL; longer text is cut off.
inline constexpr std::size_t kLineSize = 1024;

#ifdef GML_MOD_FORMAT
namespace detail {

// Not constexpr: a format string that reaches it fails to compile, and the error names it.
inline void format_string_has_a_printf_conversion() {}

// Whether `text` holds a printf conversion such as %d, %08lX, %.*s or %%: a call left in the
// printf style, which std::format would print as it is. A % before a space or at the end isn't
// one: "50% done" is fine.
constexpr bool has_printf_conversion(std::string_view text) {
  constexpr std::string_view kFlags = "-+#0";
  constexpr std::string_view kLengths = "hljztLI";
  constexpr std::string_view kConversions = "diouxXeEfFgGaAcspn%";
  auto is_width = [](char c) { return (c >= '0' && c <= '9') || c == '.' || c == '*'; };

  for (std::size_t i = 0; i < text.size(); ++i) {
    if (text[i] != '%') continue;
    std::size_t j = i + 1;
    while (j < text.size() && kFlags.find(text[j]) != std::string_view::npos) ++j;
    while (j < text.size() && is_width(text[j])) ++j;
    while (j < text.size() && kLengths.find(text[j]) != std::string_view::npos) ++j;
    if (j < text.size() && kConversions.find(text[j]) != std::string_view::npos) return true;
  }
  return false;
}

// The line `format` gives, cut to kLineSize - 1 bytes.
inline std::string format_line(std::string_view format, std::format_args args) {
  std::string line = std::vformat(format, args);
  if (line.size() >= kLineSize) line.resize(kLineSize - 1);
  return line;
}

}  // namespace detail

// A std::format string for Args, checked at compile time, that also refuses printf conversions.
template <typename... Args>
class FormatString {
 public:
  template <typename S>
    requires std::is_convertible_v<const S&, std::string_view>
  consteval FormatString(const S& text)  // NOLINT(*-explicit-*) -- a string literal converts
      : format_(text) {
    if (detail::has_printf_conversion(std::string_view(text))) {
      detail::format_string_has_a_printf_conversion();
    }
  }
  std::string_view get() const { return format_.get(); }

 private:
  std::format_string<Args...> format_;
};
#endif

// The reply to a command (Host::on_command): text appended in order.
class Reply {
 public:
  Reply(gml_mod_reply_fn write, void* ctx) : write_(write), ctx_(ctx) {}

  void text(const char* s) const { write_(ctx_, s); }
#ifdef GML_MOD_FORMAT
  template <typename... Args>
  void print(FormatString<std::type_identity_t<Args>...> format, const Args&... args) const {
    write_(ctx_, detail::format_line(format.get(), std::make_format_args(args...)).c_str());
  }
#else
  GML_MOD_PRINTF(2, 3) void print(const char* format, ...) const {
    std::array<char, kLineSize> line{};
    va_list args;  // NOLINT(cppcoreguidelines-init-variables) -- va_start initialises it
    va_start(args, format);
    std::vsnprintf(line.data(), line.size(), format, args);
    va_end(args);
    write_(ctx_, line.data());
  }
#endif

 private:
  gml_mod_reply_fn write_;
  void* ctx_;
};

// A command handler: true if it knew the command. `line` is the whole command line.
using CommandHandler = bool (*)(std::string_view line, const Reply& reply);

class Host {
 public:
  Host() = default;
  explicit Host(const gml_mod_host& raw) : raw_(raw) {}

  // Reloads so far: 0 on the first load.
  unsigned generation() const { return raw_.generation; }

#ifdef GML_MOD_FORMAT
  template <typename... Args>
  void log(gml_mod_log_level level, FormatString<std::type_identity_t<Args>...> format,
           const Args&... args) const {
    vlog(level, format.get(), std::make_format_args(args...));
  }
  template <typename... Args>
  void info(FormatString<std::type_identity_t<Args>...> format, const Args&... args) const {
    vlog(GML_MOD_LOG_INFO, format.get(), std::make_format_args(args...));
  }
  template <typename... Args>
  void error(FormatString<std::type_identity_t<Args>...> format, const Args&... args) const {
    vlog(GML_MOD_LOG_ERROR, format.get(), std::make_format_args(args...));
  }
#else
  GML_MOD_PRINTF(3, 4) void log(gml_mod_log_level level, const char* format, ...) const {
    va_list args;  // NOLINT(cppcoreguidelines-init-variables) -- va_start initialises it
    va_start(args, format);
    vlog(level, format, args);
    va_end(args);
  }
  GML_MOD_PRINTF(2, 3) void info(const char* format, ...) const {
    va_list args;  // NOLINT(cppcoreguidelines-init-variables) -- va_start initialises it
    va_start(args, format);
    vlog(GML_MOD_LOG_INFO, format, args);
    va_end(args);
  }
  GML_MOD_PRINTF(2, 3) void error(const char* format, ...) const {
    va_list args;  // NOLINT(cppcoreguidelines-init-variables) -- va_start initialises it
    va_start(args, format);
    vlog(GML_MOD_LOG_ERROR, format, args);
    va_end(args);
  }
#endif

  // hook(target, &my_detour, &original), with original declared as the detour's pointer type.
  template <typename Fn>
  bool hook(void* target, Fn detour, Fn* original) const {
    static_assert(std::is_pointer_v<Fn>, "hook takes function pointers");
    // NOLINTBEGIN(cppcoreguidelines-pro-type-reinterpret-cast) -- the C ABI takes them as void*
    return raw_.hook(raw_.ctx, target, reinterpret_cast<void*>(detour),
                     reinterpret_cast<void**>(original)) == 0;
    // NOLINTEND(cppcoreguidelines-pro-type-reinterpret-cast)
  }
  bool unhook(void* target) const { return raw_.unhook(raw_.ctx, target) == 0; }

  // A T that survives reloads: zero-filled the first time (no constructor runs), and never
  // destroyed. If T's layout changes between builds, give it a new name.
  template <typename T>
  T* state(const char* name) const {
    static_assert(std::is_trivially_copyable_v<T>, "reload state is raw memory: no constructors");
    return static_cast<T*>(raw_.state(raw_.ctx, name, sizeof(T)));
  }

  // Handle the commands the loader doesn't know itself (the hot-reload host's port: `log`,
  // `status` and the like stay the host's). Set it in init; the host forgets it on unload.
  void on_command(CommandHandler handler) const {
    if (raw_.set_command_handler == nullptr) return;
    if (handler == nullptr) {
      raw_.set_command_handler(raw_.ctx, nullptr, nullptr);
      return;
    }
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast) -- the C ABI passes it as void*
    raw_.set_command_handler(raw_.ctx, &dispatch, reinterpret_cast<void*>(handler));
  }

  const gml_mod_host& raw() const { return raw_; }

 private:
#ifdef GML_MOD_FORMAT
  // Out of line from the templates above, so a call site only builds its argument list.
  void vlog(gml_mod_log_level level, std::string_view format, std::format_args args) const {
    raw_.log(raw_.ctx, level, detail::format_line(format, args).c_str());
  }
#else
  GML_MOD_PRINTF(3, 0) void vlog(gml_mod_log_level level, const char* format, va_list args) const {
    std::array<char, kLineSize> line{};
    std::vsnprintf(line.data(), line.size(), format, args);
    raw_.log(raw_.ctx, level, line.data());
  }
#endif

  static int dispatch(void* user, const char* line, gml_mod_reply_fn write, void* reply_ctx) {
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast) -- the C ABI passes it as void*
    auto handler = reinterpret_cast<CommandHandler>(user);
    return handler((line != nullptr) ? line : "", Reply(write, reply_ctx)) ? 0 : 1;
  }

  gml_mod_host raw_{};
};

namespace detail {
// NOLINTNEXTLINE(cppcoreguidelines-avoid-non-const-global-variables) -- set by GML_MOD's init
inline Host instance;
}  // namespace detail

// The host the mod was started with (valid between init and shutdown).
inline Host& host() { return detail::instance; }

}  // namespace gml::mod
