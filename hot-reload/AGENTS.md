# hot-reload: rules for changing it

The user guide is [README.md](README.md); the structure is in
[docs/ARCHITECTURE.md](../docs/ARCHITECTURE.md#hot-reload). The repository's standards apply;
these rules are this library's own.

*   **`mod_abi.h` is an ABI.** Mods and hosts are built separately, by different projects. Any
    incompatible change to `gml_mod_host`, the exports or the meaning of a field bumps
    `GML_MOD_ABI_VERSION`, marks new members `Since ABI <n>`, and says so in the commit message;
    the README's contract section changes with it. `mod_abi.h` stays plain C, so any language can
    implement either side.
*   **The host owns what outlives a call into the mod**: hooks (removed on unload), reload state
    (kept), the command handler (forgotten on unload). A new kind of resource a mod can hold goes
    through the host the same way, or the mod can't be unloaded safely.
*   **Old copies of the mod are never unmapped**: a game thread may still be running their code.
*   **Every call into the mod is wrapped** in SEH like `CallInit` (no C++ objects with
    destructors in those functions) and runs under `mod_mutex`, never during a load, unload or
    reload ([entry-points](../docs/standards/entry-points.md)).
*   **`DllMain` only starts the start thread.**
*   **The host is reproducible**: its types go in `namespace gml::host`, never an anonymous
    namespace (the top-level `CMakeLists.txt` says why).
*   **The host is a development tool and is never shipped**: its command port is off unless
    configured, and nothing in `mod_abi.h` may need the host to work, so a release loader can start
    the same mod.
*   A change to loading, unloading, hooks or commands is shown in `tests/reload-test.ps1` (Windows;
    CI runs it in `task verify`); a change to how a hook is made (`host/hooks.cc`), in
    `tests/hook_test.cc` with the code it covers assembled by hand.
