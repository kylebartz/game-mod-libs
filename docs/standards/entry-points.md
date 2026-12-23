---
rule: Where a game, a loader or a mod calls in (DLL exports, DllMain, hook detours, the host's callbacks, thread entries), the entry is thin, lets no exception or crash cross, and contains a failure in one place.
read-when: Adding or changing an export, DllMain, a detour, a function in gml_mod_host, a call from the host into the mod, or a thread entry.
---

# Entry points

Code here is called by programs we don't control, at the C ABI or the operating system's level:

*   **The mod contract** (`mod_abi.h`): the host calls the mod's `gml_mod_init`, `gml_mod_shutdown`
    and command handler; the mod calls the host's `gml_mod_host` functions (`log`, `hook`, `state`,
    ...). `GML_MOD` and `gml::mod::Host` (`mod.h`) are the C++ side of both.
*   **The host's own entries**: `DllMain`, its thread entry functions, and the hooks it installs for
    mods.
*   **The Archipelago client's public calls**, made from a game's thread at any time.

The rules:

*   **Thin.** An entry function calls the real logic and handles its failure in one branch; the
    logic is an ordinary function that returns its failure ([errors](errors.md)).
*   **Nothing crosses.** No C++ exception crosses the C ABI or a public call. Where the host calls
    the mod, a crash in the mod is caught (SEH: `CallInit`, `CallCommand`, `CallShutdown`) and
    becomes a logged error and a refused load or command, not a dead game.
*   **The fallback is safe for the caller.** A failed `hook` returns nonzero and leaves the target
    unhooked; a failed init leaves nothing of the mod installed; a crashed command handler replies
    with an error. No half-done state is left behind.
*   **`DllMain` does almost nothing**: under the loader lock it may only start the thread that does
    the work (the host's `StartupThread`). No loading, no waiting, no file or network I/O.
*   **Changing the contract is changing the ABI**: AGENTS.md, "The hot-reload contract is an ABI".

## Why

An exception or crash inside a call from a game, or across the C ABI, takes the game down with a
call stack that points into the engine or the loader. Work in `DllMain` deadlocks the process on
the loader lock. Error handling spread across every entry gets forgotten in the one that fails.
One shape for every entry makes "what happens when this fails while a game calls us?" answerable
for all of them at once.

## Boundary test

*For every function in the diff that a game, loader or mod can call: can an exception or crash
leave it, and does its failure branch leave the caller in a safe state?*

*   Passes: a new `gml_mod_host` function whose host side validates its arguments, takes its lock,
    and returns nonzero on failure, added with an ABI bump.
*   Fails: a new host call into the mod that isn't wrapped like `CallCommand`.
*   Fails: `DllMain` reading the ini file before starting the thread.
