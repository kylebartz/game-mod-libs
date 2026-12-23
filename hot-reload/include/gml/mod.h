// Copyright 2026 Kyle Bartz
// SPDX-License-Identifier: MIT

// C++ conveniences over gml/mod_abi.h. Header-only; the ABI is still the C one.
//
// Log lines and replies are std::format-style, checked at compile time:
// host.Info("hooked {} at {:#x}", name, address).
#ifndef HOT_RELOAD_INCLUDE_GML_MOD_H_
#define HOT_RELOAD_INCLUDE_GML_MOD_H_

#include <cstddef>
#include <format>
#include <string>
#include <string_view>
#include <type_traits>
#include <version>

#include "gml/mod_abi.h"

#if !defined(__cpp_lib_format) || __cpp_lib_format < 202207L
#error "gml/mod.h needs std::format_string: C++20 and a standard library from 2022 on"
#endif

// Define a mod's entry points:
//   GML_MOD(OnInit, OnShutdown)
// with  bool OnInit(gml::mod::Host& host)  and  void OnShutdown().
// NOLINTNEXTLINE(cppcoreguidelines-macro-usage) -- it defines the exported C functions
#define GML_MOD(init_fn, shutdown_fn)                                   \
  extern "C" GML_MOD_EXPORT int gml_mod_init(const gml_mod_host* raw) { \
    if (!raw || raw->abi_version != GML_MOD_ABI_VERSION) return -1;     \
    ::gml::mod::CurrentHost() = ::gml::mod::Host(*raw);                 \
    return init_fn(::gml::mod::CurrentHost()) ? 0 : 1;                  \
  }                                                                     \
  extern "C" GML_MOD_EXPORT void gml_mod_shutdown(void) { shutdown_fn(); }

namespace gml::mod {

// The longest log line or reply part, in bytes with its NUL; longer text is cut off.
inline constexpr size_t kLineSize = 1024;

namespace detail {

// Not constexpr: a format string that reaches it fails to compile, and the error names it.
inline void FormatStringHasAPrintfConversion() {}

// Whether `text` holds a printf conversion such as %d, %08lX, %.*s or %%: a call left in the
// printf style, which std::format would print as it is. A % before a space or at the end isn't
// one: "50% done" is fine.
constexpr bool HasPrintfConversion(std::string_view text) {
  constexpr std::string_view kFlags = "-+#0";
  constexpr std::string_view kLengths = "hljztLI";
  constexpr std::string_view kConversions = "diouxXeEfFgGaAcspn%";
  auto is_width = [](char c) { return (c >= '0' && c <= '9') || c == '.' || c == '*'; };

  for (size_t i = 0; i < text.size(); ++i) {
    if (text[i] != '%') continue;
    size_t j = i + 1;
    while (j < text.size() && kFlags.find(text[j]) != std::string_view::npos) ++j;
    while (j < text.size() && is_width(text[j])) ++j;
    while (j < text.size() && kLengths.find(text[j]) != std::string_view::npos) ++j;
    if (j < text.size() && kConversions.find(text[j]) != std::string_view::npos) return true;
  }
  return false;
}

// The line `format` gives, cut to kLineSize - 1 bytes.
inline std::string FormatLine(std::string_view format, std::format_args args) {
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
  // NOLINTNEXTLINE(google-explicit-constructor) -- a string literal converts, as for std::format
  consteval FormatString(const S& text) : format_(text) {
    if (detail::HasPrintfConversion(format_.get())) {
      detail::FormatStringHasAPrintfConversion();
    }
  }
  [[nodiscard]] std::string_view Get() const { return format_.get(); }

 private:
  std::format_string<Args...> format_;
};

// The reply to a command (Host::OnCommand): text appended in order.
class Reply {
 public:
  Reply(gml_mod_reply_fn write, void* ctx) : write_(write), ctx_(ctx) {}

  // Appends `s` as it is, or a formatted part (Print) cut to kLineSize - 1 bytes.
  void Text(const char* s) const { write_(ctx_, s); }
  template <typename... Args>
  void Print(FormatString<std::type_identity_t<Args>...> format, const Args&... args) const {
    write_(ctx_, detail::FormatLine(format.Get(), std::make_format_args(args...)).c_str());
  }

 private:
  gml_mod_reply_fn write_;
  void* ctx_;
};

// A command handler: true if it knew the command. `line` is the whole command line.
using CommandHandler = bool (*)(std::string_view line, const Reply& reply);

// The loader's functions, as C++: logging, hooks, state that survives reloads and the command
// handler, over a copy of the gml_mod_host the mod was started with; GML_MOD makes the one that
// gml::mod::CurrentHost() returns. The hot-reload host takes these calls from any of the mod's
// threads.
class Host {
 public:
  Host() = default;  // no loader: only for a Host that GML_MOD assigns before init
  explicit Host(const gml_mod_host& raw) : raw_(raw) {}

  // Reloads so far: 0 on the first load.
  [[nodiscard]] unsigned Generation() const { return raw_.generation; }

  // A line in the loader's log at `level` (Info and Error: at those levels), formatted with
  // std::format and cut to kLineSize - 1 bytes.
  template <typename... Args>
  void Log(gml_mod_log_level level, FormatString<std::type_identity_t<Args>...> format,
           const Args&... args) const {
    Vlog(level, format.Get(), std::make_format_args(args...));
  }
  template <typename... Args>
  void Info(FormatString<std::type_identity_t<Args>...> format, const Args&... args) const {
    Vlog(GML_MOD_LOG_INFO, format.Get(), std::make_format_args(args...));
  }
  template <typename... Args>
  void Error(FormatString<std::type_identity_t<Args>...> format, const Args&... args) const {
    Vlog(GML_MOD_LOG_ERROR, format.Get(), std::make_format_args(args...));
  }

  // Hook(target, &MyDetour, &original), with original declared as the detour's pointer type:
  // calls to target go to the detour, and original runs the code that was there. original is set
  // before any call can reach the detour, even one on another thread before Hook returns. False
  // if the loader refused (the hot-reload host logs why), leaving original as it was. The loader
  // removes the mod's hooks on unload.
  template <typename Fn>
  [[nodiscard]] bool Hook(void* target, Fn detour, Fn* original) const {
    static_assert(std::is_pointer_v<Fn>, "hook takes function pointers");
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast) -- the C ABI takes it as void*
    void* const detour_address = reinterpret_cast<void*>(detour);
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast) -- the C ABI takes it as void**
    void** const original_address = reinterpret_cast<void**>(original);
    return raw_.hook(raw_.ctx, target, detour_address, original_address) == 0;
  }
  // Removes the mod's hook on target; false if it had none there or it couldn't be removed.
  [[nodiscard]] bool Unhook(void* target) const { return raw_.unhook(raw_.ctx, target) == 0; }

  // A T that survives reloads: zero-filled the first time (no constructor runs), and never
  // destroyed. If T's layout changes between builds, give it a new name.
  template <typename T>
  T* State(const char* name) const {
    static_assert(std::is_trivially_copyable_v<T>, "reload state is raw memory: no constructors");
    return static_cast<T*>(raw_.state(raw_.ctx, name, sizeof(T)));
  }

  // Handle the commands the loader doesn't know itself (the hot-reload host's port: `log`,
  // `status` and the like stay the host's). Set it in init; the host forgets it on unload.
  void OnCommand(CommandHandler handler) const {
    if (raw_.set_command_handler == nullptr) return;
    if (handler == nullptr) {
      raw_.set_command_handler(raw_.ctx, nullptr, nullptr);
      return;
    }
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast) -- the C ABI passes it as void*
    raw_.set_command_handler(raw_.ctx, &Dispatch, reinterpret_cast<void*>(handler));
  }

  // The C functions themselves, for what this class doesn't wrap.
  [[nodiscard]] const gml_mod_host& Raw() const { return raw_; }

 private:
  // Out of line from the templates above, so a call site only builds its argument list.
  void Vlog(gml_mod_log_level level, std::string_view format, std::format_args args) const {
    raw_.log(raw_.ctx, level, detail::FormatLine(format, args).c_str());
  }

  static int Dispatch(void* user, const char* line, gml_mod_reply_fn write, void* reply_ctx) {
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast) -- the C ABI passes it as void*
    auto handler = reinterpret_cast<CommandHandler>(user);
    return handler((line != nullptr) ? line : "", Reply(write, reply_ctx)) ? 0 : 1;
  }

  gml_mod_host raw_{};
};

// The host the mod was started with (valid between init and shutdown; GML_MOD's init sets it).
inline Host& CurrentHost() {
  static Host current;
  return current;
}

}  // namespace gml::mod

#endif  // HOT_RELOAD_INCLUDE_GML_MOD_H_
