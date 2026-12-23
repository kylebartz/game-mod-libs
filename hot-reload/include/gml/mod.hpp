// C++ conveniences over gml/mod.h. Header-only; the ABI is still the C one.
#pragma once

#include <cstdarg>
#include <cstdio>
#include <string_view>
#include <type_traits>

#include "mod.h"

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

// The reply to a command (Host::on_command): text appended in order.
class Reply {
 public:
  Reply(gml_mod_reply_fn write, void* ctx) : write_(write), ctx_(ctx) {}

  void text(const char* s) const { write_(ctx_, s); }
  void print(const char* format, ...) const {
    char line[1024];
    va_list args;  // NOLINT(cppcoreguidelines-init-variables) -- va_start initialises it
    va_start(args, format);
    std::vsnprintf(line, sizeof line, format, args);
    va_end(args);
    write_(ctx_, line);
  }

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

  void log(gml_mod_log_level level, const char* format, ...) const {
    va_list args;  // NOLINT(cppcoreguidelines-init-variables) -- va_start initialises it
    va_start(args, format);
    vlog(level, format, args);
    va_end(args);
  }
  void info(const char* format, ...) const {
    va_list args;  // NOLINT(cppcoreguidelines-init-variables) -- va_start initialises it
    va_start(args, format);
    vlog(GML_MOD_LOG_INFO, format, args);
    va_end(args);
  }
  void error(const char* format, ...) const {
    va_list args;  // NOLINT(cppcoreguidelines-init-variables) -- va_start initialises it
    va_start(args, format);
    vlog(GML_MOD_LOG_ERROR, format, args);
    va_end(args);
  }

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
  void vlog(gml_mod_log_level level, const char* format, va_list args) const {
    char line[1024];
    std::vsnprintf(line, sizeof line, format, args);
    raw_.log(raw_.ctx, level, line);
  }

  static int dispatch(void* user, const char* line, gml_mod_reply_fn write, void* reply_ctx) {
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast) -- the C ABI passes it as void*
    auto handler = reinterpret_cast<CommandHandler>(user);
    return handler((line != nullptr) ? line : "", Reply(write, reply_ctx)) ? 0 : 1;
  }

  gml_mod_host raw_{};
};

namespace detail {
inline Host instance;
}  // namespace detail

// The host the mod was started with (valid between init and shutdown).
inline Host& host() { return detail::instance; }

}  // namespace gml::mod
