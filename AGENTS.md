# Agent guide

Libraries for native (C++ DLL) game mods on Windows, consumed by game projects through CMake
FetchContent pinned to a commit (code-vein-ap is one). Read README.md first; it covers using and
building the repository.

## Layout

- `hot-reload/` (`GML_HOT_RELOAD`): the host/mod contract (`include/gml/mod.h`, plain C, and its
  C++ wrapper `mod.hpp`), the host DLL (`host/`, Windows only), a fake game and sample mod
  (`examples/`), and the end-to-end reload test (`tests/reload-test.ps1`). Its README is the
  user guide.
- `archipelago/` (`GML_ARCHIPELAGO`): the Archipelago client core (`include/gml/archipelago/`,
  `src/`), its unit, fake-server and real-server smoke tests (`tests/`). Portable C++20: it also
  builds and is tested natively on Linux.
- Each library is optional; a consumer turns off what it doesn't use, and pays for no download
  it doesn't need.
- `cmake/clang-cl-cross.cmake`: the cross toolchain (clang-cl against `$WINSDK_DIR`).
- `CMakePresets.json`: `msvc` (Windows), `cross` (clang-cl from Linux/macOS), `native` (the
  portable parts and their tests).
- `flake.nix`: the dev shells (`default` with the cross toolchain and Windows SDK; `native`
  without them, which CI uses on Linux) and the formatter (`nix fmt`, `nix fmt -- --check`).

## Commands

`Taskfile.yaml`, in the Nix dev shell (`nix develop`) or a Visual Studio developer prompt on
Windows (README, "Building"):

- `task verify`: the gate. Format check, build with warnings as errors, every test that runs on
  this platform. CI runs exactly this; run it before pushing.
- `task build` / `task test` (`PRESET=msvc|cross|native`; the default is `msvc` on Windows,
  `native` elsewhere), `task smoke` (real Archipelago server, x86_64 Linux).
- `task fmt`: format C/C++ and Nix. Run it before committing.

A check belongs in a task that `verify` runs, never only in the CI workflow.

## Rules

- **The hot-reload contract is an ABI.** Mods and hosts are built separately, and `GML_MOD`
  (`mod.hpp`) refuses a host whose `abi_version` differs. Any incompatible change to
  `gml_mod_host`, the exported names or the meaning of a field bumps `GML_MOD_ABI_VERSION` in
  `mod.h`, marks new members `Since ABI <n>`, and says so in the commit message (see 0b0c679).
- **Public headers are an API.** `hot-reload/include/` and `archipelago/include/` are what
  consumers compile against; an incompatible change needs a version bump (`project(VERSION)`)
  and a note in the commit message. Consumers pin a commit and move the pin themselves, so
  before pushing, check that code-vein-ap builds against the change (configure it with
  `-DFETCHCONTENT_SOURCE_DIR_GAME-MOD-LIBS=<this checkout>`).
- **archipelago/SPEC.md binds the client.** It says what the library enforces (Part 1) and
  what an integration must do (Part 2). Read it before changing the client; a behaviour change
  updates it in the same commit. Tests cover its rules: unit tests for the core, the fake server
  for what a real server can't be made to do, the smoke test for the real server.
- **Windows builds are reproducible**: the same commit gives the same bytes in any build folder
  (top-level `CMakeLists.txt` explains the flags). Code that must stay reproducible (the host)
  keeps its types in named namespaces, not anonymous ones.
- **Never ship the hot-reload host**: it is a development tool with an unauthenticated port.
  Nothing here may make a release depend on it.
- Every downloaded dependency is pinned with a hash, and listed with its license in its
  library's README. Self-hosted Renovate (`.renovaterc.json5`, `.renovate/`, the `Renovate`
  workflow) opens update pull requests for them, the actions and `flake.lock`; nothing merges by
  itself. A download stays `URL` + `URL_HASH` as a GitHub URL with the version in it, so Renovate
  finds it and `.renovate/refresh-url-hashes.sh` can refresh the hash.
- Keep the repository free of any one developer's setup: no machine names or local paths.
- Commit messages are in the past tense like the history ("Added …"), and say why.
