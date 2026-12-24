# Architecture

How the repository is built **today**. This file changes with the code that changes the
structure. What the libraries do for their users is in their READMEs and in
[archipelago/SPEC.md](../archipelago/SPEC.md); rules for writing the code are in
[standards/](standards/README.md).

## The two libraries

Each is a folder with its own `CMakeLists.txt`, switched on by an option of the top-level project
(`GML_HOT_RELOAD`, `GML_ARCHIPELAGO`), so a consumer builds and downloads only what it uses. They
don't depend on each other.

| Library | Targets | Public headers | Builds on |
|---|---|---|---|
| hot-reload | `gml::mod` (INTERFACE: the contract), `gml::hot-reload-host` (the host DLL), `gml_install_hot_reload_host()` | `hot-reload/include/gml/mod_abi.h`, `mod.h` | `gml::mod`: any platform (C, or C++20); the host: Windows only, C++23, with safetyhook |
| archipelago | `gml::archipelago-core`, `gml::archipelago-session`, `gml::archipelago` (the client) | `archipelago/include/gml/archipelago/*.h` | Windows and natively (C++20); the session with apclientpp, IXWebSocket, Mbed TLS, zlib, nlohmann/json |

Everything a consumer can include is under an `include/gml/` folder; `src/` is private.
Dependencies are fetched by CMake as release archives pinned by hash and compiled into the
libraries' own static targets (`gml_archipelago_zlib`, `gml_safetyhook`, ...), so their own CMake
builds and install rules stay out of the consumer's build. Their include directories are SYSTEM,
and their sources are compiled without warnings (`gml_third_party`).

Our own targets link `gml_options` (`cmake/options.cmake`) PRIVATE: the warnings, the C++
standard and the common definitions. A requirement a consumer must meet too (the standard a
public header needs) stays on the target as PUBLIC.

## hot-reload

| File | Does |
|---|---|
| `include/gml/mod_abi.h` | the contract, plain C: `gml_mod_host` (logging, hooks, reload state, the command handler), the mod's two exports, `GML_MOD_ABI_VERSION` |
| `include/gml/mod.h` | C++ over it: `GML_MOD(init, shutdown)`, `gml::mod::Host` (`std::format`-style logging, typed `Hook`, `State<T>`, `OnCommand`), `Reply` |
| `host/host.cc` | the host DLL: the ini, the log file, loading a copy of the mod and calling it under SEH, removing its hooks on unload, the command port, the file watcher |
| `host/hooks.cc` | the hooks: inline hooks on safetyhook's trampolines, the jump written by the host with every other thread suspended and any stopped inside the overwritten instructions moved into the trampoline (`Hook`), refused when the patch would overwrite code past the function's end (`PatchFits`, from the unwind table) or a call that returns inside it; `HookSet`, the mod's hooks, whose trampolines are never freed, since a call may still be in a detour or a trampoline |
| `examples/fake-game`, `examples/sample-mod` | a stand-in game and a mod built twice, for `tests/reload-test.ps1` |
| `tests/log_format_test.cc` | `mod.h`'s logging against a fake host, on any platform (CTest) |
| `tests/hook_test.cc` | the hooks on hand-assembled functions with unwind entries, Windows (CTest) |

**The contract and its ABI.** The host fills a `gml_mod_host` and passes it to the mod's
`gml_mod_init`. `abi_version` is `GML_MOD_ABI_VERSION`; `GML_MOD` refuses a host whose version
differs from the one the mod was built with. Members added later say `Since ABI <n>`. A release
loader can provide the same functions without the host.

**What the host owns.** Hooks (removed on unload; the trampoline of every hook ever added is kept
for the life of the process, since a game thread may still be in one), reload state blocks
(`VirtualAlloc`, never freed), the command handler (forgotten on unload). Each load maps a fresh
copy of the mod file, and old copies are never unmapped, since a game thread may still be running
their code.

## archipelago

| Part | Files | Does |
|---|---|---|
| core | `check_log`, `items`, `item_list_cache`, `location_cache`, `text` (internal) | the file formats and the rules as pure logic: check log, save binding, item ledger and tracker, re-sync planning, caches; no network, no threads |
| session | `session`, `src/wswrap/wswrap.hpp` | the protocol: apclientpp over IXWebSocket on the session's I/O thread; packets become events, sends are queued; data package cache |
| client | `client` | a session and the core with the correctness rules between them: binding, checks logged before sending, items handed out through `PendingItems`, rollback detection and re-sync |

`wswrap.hpp` implements apclientpp's socket interface over IXWebSocket and is found first on the
include path, so websocketpp, asio and OpenSSL aren't needed. apclientpp's `printf` output is
redirected into the session's `Log` events.

## Threads

| Thread | Runs | Started and stopped by |
|---|---|---|
| A consumer's thread (usually its game thread) | every public `Client` and `Session` call; never waits for the network | the game |
| The session's I/O thread | the WebSocket, JSON parsing, the handshake and reconnects, the client's packet bookkeeping (as session hooks), cache writes | `Session`'s constructor; stopped and joined by its destructor |
| The host's start thread | reading the ini, the first load of the mod (its `gml_mod_init`) | `DllMain` of the host; ends when the first load is done |
| The host's command thread | one command at a time from the port: `reload`, `status`, ..., and the mod's command handler | the start thread, if a port is set; runs until the process exits |
| The host's watch thread | polls the mod file and reloads it when it changes | the start thread, if `watch` is on; runs until the process exits |

Locks. In the client, `m` guards everything; game-facing calls take it on their thread and the
session's hooks take it on the I/O thread. Under the client's `m` the client may call the session
(which only queues or reads its own state), never the other way round. In the session, `m`
guards what other threads see (events, queued commands, state, names); only the I/O thread
touches apclientpp. In the host, `mod_mutex` (recursive) makes loads, unloads, reloads and mod
commands run one at a time; separate mutexes guard the log, hooks, state blocks and the handler.

## Boundaries

Where the code meets something it doesn't control ([entry-points](standards/entry-points.md)):

*   **The mod contract** (`mod_abi.h`): calls between the host and a mod, both ways, in C. The host
    wraps its calls into the mod in SEH (`CallInit`, `CallCommand`, `CallShutdown`).
*   **Windows and the game**: the host's `DllMain` (only starts the start thread), the host's
    patches of game code (only through `gml_mod_host.hook`).
*   **The Archipelago server**: everything it sends is parsed on the I/O thread, with apclientpp's
    and nlohmann/json's exceptions caught there; malformed packets are dropped with a `Log` event.
*   **The consumer's game**: the public headers. No exception leaves them, and the client never
    calls back into the mod ([threads](standards/threads.md)).

## Reproducible builds

The same commit gives the same Windows binaries in any build folder: `/Brepro` and the path
mapping flags in the top-level `CMakeLists.txt` apply to every target, dependencies included.
clang-cl and MSVC name types in anonymous namespaces after the source's absolute path
(`?A0x<hash>`), so code that must stay reproducible (the host) keeps its types in a named
namespace (`gml::host`). Such a name reaches the DLL through RTTI (`std::function`, `shared_ptr`,
exceptions, `typeid`), and every build of the host checks for one after linking
(`cmake/check-reproducible.cmake`): one fails the build, naming the type.
