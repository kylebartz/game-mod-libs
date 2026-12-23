# hot-reload

Reload a mod DLL inside a running game, without restarting the game.

A small host DLL (`hot-reload-host.dll`) goes into the game through whatever DLL loader you already use
(Ultimate ASI Loader, a proxy DLL, an injector). It loads your mod, and reloads it when the mod
file changes or when told to over a localhost port. Edit, build, and the running game picks up
the new code in a second or two.

Reloading native code in a running process is only safe if nothing still points into the old
code. So the host, not the mod, owns what outlives a call into the mod:

- **Hooks** go through the host, which removes any the mod left installed when it unloads.
- **State** that must survive a reload lives in blocks the host keeps (`host.state<T>("name")`).
- The mod's **command handler** is forgotten when it unloads.
- Old copies of the mod are never unmapped, since a game thread may still be running them.

## The contract

A mod is a DLL that exports two functions (`include/gml/mod.h`, plain C):

```c
int  gml_mod_init(const gml_mod_host *host);  /* 0: started */
void gml_mod_shutdown(void);              /* stop threads, undo what the host doesn't own */
```

In C++, `include/gml/mod.hpp` wraps it:

```cpp
#include <gml/mod.hpp>

bool on_command(std::string_view line, const gml::mod::Reply& reply) {
  if (line != "ping") return false;  // not ours: the host replies with an error
  reply.print("pong");
  return true;
}

bool on_init(gml::mod::Host& host) {
  host.info("loaded, generation %u", host.generation());
  host.on_command(&on_command);
  return host.hook(target, &my_detour, &original);
}
void on_shutdown() {}

GML_MOD(on_init, on_shutdown)
```

### Log lines and replies

`host.log`, `host.info`, `host.error` and `reply.print` format a line of up to 1023 bytes
(`gml::mod::kLineSize`, longer text is cut off), on the mod's side; the host gets the text. Two
styles, one per mod:

- **printf-style**, the default (C++17): `host.info("loaded, generation %u", host.generation())`.
  clang and GCC check each call against its arguments (`-Wformat`); MSVC doesn't.
- **`std::format`-style**, with `GML_MOD_FORMAT` defined for the whole mod (C++20):
  `host.info("hooked {} at {:#x}", name, address)`. Every compiler checks the format against the
  arguments at compile time, and a printf conversion left in a format (`"count %d"`) fails to
  compile too, so a call missed in a conversion can't print `%d`. It costs the mod `std::format`'s
  code (about 250 KB in a release DLL, measured in code-vein-ap).

```cmake
target_compile_definitions(my-mod PRIVATE GML_MOD_FORMAT)
```

Every file of a mod includes `mod.hpp` the same way: the two styles are different classes.

The contract doesn't depend on the host: a release build of the mod can be started by any loader
that provides `gml_mod_host`'s functions, without hot reload.

## Using it in a project

With [game-mod-libs](../README.md) fetched (`GML_HOT_RELOAD` on):

```cmake
add_library(my-mod SHARED mod.cpp)
target_link_libraries(my-mod PRIVATE gml::mod)

# development installs only: the host, loading my-mod.dll from the same folder
option(MY_MOD_DEV "Install the hot-reload host (development builds)" ON)
if(MY_MOD_DEV)
  gml_install_hot_reload_host(DESTINATION Game/Binaries/Win64 NAME hot-reload-host.asi
                              MOD my-mod.dll PORT 27050)
endif()
```

`NAME hot-reload-host.asi` suits Ultimate ASI Loader; use whatever name your loader picks up.

**Never ship the host.** It exists for development: it takes unauthenticated commands from any
program on the machine (when its port is on), and loads whatever the ini points at. Release
builds install the mod alone, started by the release loader; the contract above needs no host.
Commands are off unless `PORT` is given.

## Configuration

`hot-reload-host.ini`, next to the host:

```ini
[hot-reload]
mod = my-mod.dll ; relative to the host's folder
port = 27050     ; commands on 127.0.0.1; missing or 0: off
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
| anything else | the mod's command handler's reply, or `error: ...` if there is none or it doesn't know the command |

`status` also says whether the mod has set a command handler (`commands`). The handler runs on
the host's command thread, never during a load, unload or reload, and one command at a time; to
touch the game, hand the work to a game thread and wait for it. A crash in it is caught and
logged. The host's own commands come first: a mod can't take `status` or `log`.

## Testing

Built from this repository (see [Building](../README.md#building)), `build/<preset>/stage/bin`
holds a fake game, the host and a sample mod. On Windows,
`powershell -ExecutionPolicy Bypass -File build/<preset>/stage/bin/reload-test.ps1` runs the
end-to-end test, and `ctest --preset <preset>` the hook test (hand-assembled functions: a jmp stub,
a rip-relative load, a short jcc, a VEX prologue, a function shorter than the jump, hooking while
threads call it).

## Writing a reloadable mod

- Start threads in `init`, and stop *and wait for* them in `shutdown`.
- Hook through the host. Patches made by hand must be undone in `shutdown`. The host refuses a
  hook whose jump would run past the end of the function into the next one (a function shorter
  than 5 bytes, known from the unwind table); hook its caller instead.
- Set the command handler in `init` (`host.on_command`); a command arrives on the host's thread.
- Keep state that must survive reloads in `host.state<T>()`: plain data only, and no pointers
  into the mod's own code or globals (they move on reload). A connection object (a socket) can't
  survive a reload; reconnect in `init`.

## Third-party code

Fetched by CMake at a pinned version (the archive hash is in [CMakeLists.txt](CMakeLists.txt))
and built into the host. The host is never shipped, so a mod ships none of it; only `gml::mod`
(this repository's headers) goes into a mod.

| Project | Version | License | Used for |
|---|---|---|---|
| [safetyhook](https://github.com/cursey/safetyhook) | 0.8.0 | BSL-1.0 | the host's inline hooks |
| [Zydis](https://github.com/zyantific/zydis) | 4.1.0, in safetyhook's amalgamation | MIT | decoding the instructions a hook moves |

## License

MIT, see [LICENSE](../LICENSE).
