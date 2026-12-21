// C++ conveniences over mhr/mod.h. Header-only; the ABI is still the C one.
#pragma once

#include <cstdarg>
#include <cstdio>
#include <type_traits>

#include "mod.h"

// Define a mod's entry points:
//   MHR_MOD(on_init, on_shutdown)
// with  bool on_init(mhr::Host& host)  and  void on_shutdown().
#define MHR_MOD(init_fn, shutdown_fn)                                       \
  extern "C" MHR_EXPORT int mhr_mod_init(const mhr_host* raw) {            \
    if (!raw || raw->abi_version != MHR_ABI_VERSION) return -1;            \
    ::mhr::detail::instance = ::mhr::Host(*raw);                           \
    return init_fn(::mhr::host()) ? 0 : 1;                                 \
  }                                                                         \
  extern "C" MHR_EXPORT void mhr_mod_shutdown(void) { shutdown_fn(); }

namespace mhr {

class Host {
 public:
  Host() = default;
  explicit Host(const mhr_host& raw) : raw_(raw) {}

  // Reloads so far: 0 on the first load.
  unsigned generation() const { return raw_.generation; }

  void log(mhr_log_level level, const char* format, ...) const {
    va_list args;
    va_start(args, format);
    vlog(level, format, args);
    va_end(args);
  }
  void info(const char* format, ...) const {
    va_list args;
    va_start(args, format);
    vlog(MHR_LOG_INFO, format, args);
    va_end(args);
  }
  void error(const char* format, ...) const {
    va_list args;
    va_start(args, format);
    vlog(MHR_LOG_ERROR, format, args);
    va_end(args);
  }

  // hook(target, &my_detour, &original), with original declared as the detour's pointer type.
  template <typename Fn>
  bool hook(void* target, Fn detour, Fn* original) const {
    static_assert(std::is_pointer_v<Fn>, "hook takes function pointers");
    return raw_.hook(raw_.ctx, target, reinterpret_cast<void*>(detour),
                     reinterpret_cast<void**>(original)) == 0;
  }
  bool unhook(void* target) const { return raw_.unhook(raw_.ctx, target) == 0; }

  // A T that survives reloads: zero-filled the first time (no constructor runs), and never
  // destroyed. If T's layout changes between builds, give it a new name.
  template <typename T>
  T* state(const char* name) const {
    static_assert(std::is_trivially_copyable_v<T>, "reload state is raw memory: no constructors");
    return static_cast<T*>(raw_.state(raw_.ctx, name, sizeof(T)));
  }

  const mhr_host& raw() const { return raw_; }

 private:
  void vlog(mhr_log_level level, const char* format, va_list args) const {
    char line[1024];
    std::vsnprintf(line, sizeof line, format, args);
    raw_.log(raw_.ctx, level, line);
  }

  mhr_host raw_{};
};

namespace detail {
inline Host instance;
}  // namespace detail

// The host the mod was started with (valid between init and shutdown).
inline Host& host() { return detail::instance; }

}  // namespace mhr
