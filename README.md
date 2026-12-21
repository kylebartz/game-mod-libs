# mod-hot-reload

Reload a mod DLL inside a running game, without restarting the game.

A small host DLL (`mhr-host.dll`) goes into the game through whatever DLL loader you already use
(Ultimate ASI Loader, a proxy DLL, an injector). It loads your mod, and reloads it when the mod
file changes or when told to over a localhost port. Edit, build, and the running game picks up
the new code in a second or two.

Reloading native code in a running process is only safe if nothing still points into the old
code. So the host, not the mod, owns what outlives a call into the mod:

- **Hooks** go through the host, which removes any the mod left installed when it unloads.
- **State** that must survive a reload lives in blocks the host keeps (`host.state<T>("name")`).
- Old copies of the mod are never unmapped, since a game thread may still be running them.

## The contract

A mod is a DLL that exports two functions (`include/mhr/mod.h`, plain C):

```c
int  mhr_mod_init(const mhr_host *host);  /* 0: started */
void mhr_mod_shutdown(void);              /* stop threads, undo what the host doesn't own */
```

In C++, `include/mhr/mod.hpp` wraps it:

```cpp
#include <mhr/mod.hpp>

bool on_init(mhr::Host& host) {
  host.info("loaded, generation %u", host.generation());
  return host.hook(target, &my_detour, &original);
}
void on_shutdown() {}

MHR_MOD(on_init, on_shutdown)
```

The contract doesn't depend on the host: a release build of the mod can be started by any loader
that provides `mhr_host`'s functions, without hot reload.

## Using it in a project

```cmake
include(FetchContent)
FetchContent_Declare(mod-hot-reload
  GIT_REPOSITORY https://github.com/kylebartz/mod-hot-reload.git
  GIT_TAG <commit>)
FetchContent_MakeAvailable(mod-hot-reload)

add_library(my-mod SHARED mod.cpp)
target_link_libraries(my-mod PRIVATE mhr::sdk)

# development installs only: the host, loading my-mod.dll from the same folder
mhr_install_host(DESTINATION Game/Binaries/Win64 NAME mhr-host.asi MOD my-mod.dll)
```

`NAME mhr-host.asi` suits Ultimate ASI Loader; use whatever name your loader picks up.

## Configuration

`mhr-host.ini`, next to the host:

```ini
[mhr]
mod = my-mod.dll ; relative to the host's folder
port = 27050     ; commands on 127.0.0.1, 0 turns them off
watch = 1        ; reload when the mod file changes
```

The host logs to `<host name>.log` beside itself.

## Commands

Connect to `127.0.0.1:<port>`, send one line, read the reply until the connection closes:

| Command | Reply |
|---|---|
| `status` | JSON: `mod`, `loaded`, `generation`, `hooks`, `pid`, `abi`, `lastError` |
| `reload` | `ok: generation N` or `error: ...` |
| `load`, `unload` | load or unload without the other half |
| `log [lines]` | the host's and the mod's recent log lines (default 50) |

## Building

Same as any CMake project, with presets for MSVC on Windows (`cmake --workflow --preset msvc`)
and for cross-compiling from Linux or macOS with clang-cl (`cmake --workflow --preset cross`, in
the Nix dev shell, which needs the Microsoft Visual Studio license accepted: see `flake.nix`).

`build/<preset>/stage/bin` then holds a fake game, the host and a sample mod. On Windows,
`powershell -ExecutionPolicy Bypass -File build/<preset>/stage/bin/reload-test.ps1` runs the
end-to-end test.

Format with `nix fmt` (clang-format for C/C++, alejandra for Nix; `.clang-format` holds the style).
`.clangd` points clangd at the cross build's `compile_commands.json`.

## Writing a reloadable mod

- Start threads in `init`, and stop *and wait for* them in `shutdown`.
- Hook through the host. Patches made by hand must be undone in `shutdown`.
- Keep state that must survive reloads in `host.state<T>()`: plain data only, and no pointers
  into the mod's own code or globals (they move on reload). A connection object (a socket) can't
  survive a reload; reconnect in `init`.

## License

MIT, see [LICENSE](LICENSE).
