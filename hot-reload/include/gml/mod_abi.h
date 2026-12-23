/* Copyright 2026 Kyle Bartz
 * SPDX-License-Identifier: MIT */

/*
 * hot-reload: the contract between a mod DLL and whatever loads it.
 *
 * A mod exports gml_mod_init and gml_mod_shutdown. The loader passes gml_mod_init a host:
 * logging, hooks and memory that survives reloads. During development that loader is
 * hot-reload-host.dll, which can unload and reload the mod while the game runs; a release can load
 * the same mod with any loader that provides these functions.
 *
 * Plain C, so any compiler or language that can export C functions can implement either side.
 */
#ifndef HOT_RELOAD_INCLUDE_GML_MOD_ABI_H_
#define HOT_RELOAD_INCLUDE_GML_MOD_ABI_H_

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Bumped on any incompatible change to gml_mod_host. */
/* NOLINTNEXTLINE(cppcoreguidelines-macro-usage) -- C has no constexpr before C23 */
#define GML_MOD_ABI_VERSION 2

/* NOLINTNEXTLINE(cppcoreguidelines-use-enum-class,performance-enum-size) -- C has neither */
typedef enum gml_mod_log_level {
  GML_MOD_LOG_DEBUG = 0,
  GML_MOD_LOG_INFO = 1,
  GML_MOD_LOG_WARN = 2,
  GML_MOD_LOG_ERROR = 3,
} gml_mod_log_level;

/* Appends text to the reply of the command being handled. */
typedef void (*gml_mod_reply_fn)(void* reply_ctx, const char* text);

/* Handles a command line sent to the loader (the hot-reload host's port) that the loader doesn't
 * know itself: `line` is the whole line, without its newline. Write the reply with
 * reply(reply_ctx, ...), any number of times. Return 0 if the mod knows the command, nonzero if
 * not; the loader then replies with an error. Runs on the loader's thread, not a game thread. */
typedef int (*gml_mod_command_fn)(void* user, const char* line, gml_mod_reply_fn reply,
                                  void* reply_ctx);

typedef struct gml_mod_host {
  uint32_t abi_version; /* GML_MOD_ABI_VERSION of the host */
  uint32_t generation;  /* 0 on the first load, +1 for every reload */
  void* ctx;            /* pass to every function below */

  void (*log)(void* ctx, gml_mod_log_level level, const char* message);

  /* Install a hook: calls to target go to detour; *original receives a function that runs the
   * original code. *original is set before any call can reach detour, which may run on another
   * thread before hook returns; if the hook fails, *original is left as it was. The host owns
   * every hook and removes those still installed when the mod is unloaded, so a mod that crashes
   * or forgets cannot leave hooks into code that is gone. Returns 0 on success. */
  int (*hook)(void* ctx, void* target, void* detour, void** original);
  /* Remove the mod's hook on target. Returns 0 if it was removed; nonzero if the mod had none
   * there, or if it could not be removed, in which case it stays installed. */
  int (*unhook)(void* ctx, void* target);

  /* Memory that survives reloads, by name: zero-filled the first time, the same block on every
   * later call with the same name and size. NULL if the size differs from the first call. Never
   * store pointers into the mod's own code or data here: those change on reload. */
  void* (*state)(void* ctx, const char* name, size_t size);

  /* Since ABI 2. Set the mod's command handler (NULL: none), called with `user`. The loader
   * forgets it when the mod is unloaded, and never calls it during the mod's init or shutdown or
   * at the same time as itself. A loader without commands (a release) may ignore it. */
  void (*set_command_handler)(void* ctx, gml_mod_command_fn handler, void* user);
} gml_mod_host;

/* What the mod exports. gml_mod_init returns 0 if the mod started. gml_mod_shutdown must stop
 * the mod's threads and undo what it did outside the host (memory it patched by hand, objects it
 * created in the game); the host removes the mod's hooks after it returns. */
typedef int (*gml_mod_init_fn)(const gml_mod_host* host);
/* NOLINTNEXTLINE(modernize-redundant-void-arg) -- in C, () is not an empty list */
typedef void (*gml_mod_shutdown_fn)(void);

/* The exports' names, as a loader looks them up (GetProcAddress). */
/* NOLINTNEXTLINE(cppcoreguidelines-macro-usage) -- C has no constexpr before C23 */
#define GML_MOD_INIT_NAME "gml_mod_init"
/* NOLINTNEXTLINE(cppcoreguidelines-macro-usage) -- C has no constexpr before C23 */
#define GML_MOD_SHUTDOWN_NAME "gml_mod_shutdown"

#ifdef _WIN32
#define GML_MOD_EXPORT __declspec(dllexport)
#else
#define GML_MOD_EXPORT __attribute__((visibility("default")))
#endif

#ifdef __cplusplus
}
#endif

#endif /* HOT_RELOAD_INCLUDE_GML_MOD_ABI_H_ */
