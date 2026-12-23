# Agent guide

Libraries for native (C++ DLL) game mods on Windows, consumed by game projects through CMake
FetchContent pinned to a commit (code-vein-ap is one). Read README.md first; it covers using and
building the repository.

## Layout

- `hot-reload/` (`GML_HOT_RELOAD`): the host/mod contract (`include/gml/mod.h`, plain C, and its
  C++ wrapper `mod.hpp`), the host DLL (`host/`, Windows only), a fake game and sample mod
  (`examples/`), the end-to-end reload test (`tests/reload-test.ps1`), the hook test
  (`tests/hook_test.cpp`, Windows) and the logging test
  (`tests/log_format_test.cpp`, any platform). Its README is the user guide.
- `archipelago/` (`GML_ARCHIPELAGO`): the Archipelago client core (`include/gml/archipelago/`,
  `src/`), its unit, fake-server and real-server smoke tests (`tests/`). Portable C++20: it also
  builds and is tested natively on Linux.
- Each library is optional; a consumer turns off what it doesn't use, and pays for no download
  it doesn't need.
- `docs/`: the code standards (`standards/`) and the current structure (`ARCHITECTURE.md`). Each
  library also has an `AGENTS.md` with its own rules.
- `cmake/clang-cl-cross.cmake`: the cross toolchain (clang-cl against `$WINSDK_DIR`).
- `cmake/options.cmake`: `gml_options`, the warnings, standard and definitions of our own targets.
- `CMakePresets.json`: `msvc` (Windows), `cross` (clang-cl from Linux/macOS), `native` (the
  portable parts and their tests; always strict, with ASan and UBSan); `msvc-strict` and
  `cross-strict` with the compiler's and CMake's warnings as errors; `native-tsan` and `msvc-asan`
  (the tests under ThreadSanitizer and MSVC's AddressSanitizer), `native-coverage`.
- `flake.nix`: the dev shells (`default` with the cross toolchain and Windows SDK, which CI uses on
  Linux; `native` without them, for `task build` and `task test`) and the formatter (`nix fmt`,
  `nix fmt -- --check`).
- `.clang-tidy` (and nested ones where a directory differs, each with its reason): the static
  analysis, with the disabled checks and the debt. `tools/check_markers.py`: the marker check,
  shared with code-vein-ap (this repository keeps the copy), with this repository's rules in
  `tools/markers.toml`.

## Commands

`Taskfile.yaml`, in the Nix dev shell (`nix develop`) or a Visual Studio developer prompt on
Windows (README, "Building"):

- `task verify`: the gate. Format check, clang-tidy and the marker check (Linux and macOS, in the
  default dev shell), build with warnings as errors, every test that runs on this platform. CI
  runs exactly this; run it before pushing.
- `task lint` (clang-tidy on the cross build's compile database), `task markers`.
- `task build` / `task test` (`PRESET=msvc|cross|native`; the default is `msvc` on Windows,
  `native` elsewhere; `test` then runs the sanitizer build that goes with it), `task smoke` (real
  Archipelago server, x86_64 Linux), `task coverage`.
- `task fmt`: format C/C++, CMake and Nix. Run it before committing.

A check belongs in a task that `verify` runs, never only in the CI workflow.

## Rules

Code standards: [docs/standards/](docs/standards/README.md), each page with its reason and a
boundary test; the current structure: [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md). Each library
has its own rules in its `AGENTS.md` ([hot-reload](hot-reload/AGENTS.md),
[archipelago](archipelago/AGENTS.md)); read them before changing it. Open a page when its "read
when" applies. A justified exception is marked `// std-exception: <page> -- <reason>`; a `NOLINT`
names its check and a reason (`task markers` checks both).

Review of a change against the standards: [docs/REVIEW.md](docs/REVIEW.md); run it with the
`run-review` skill (`.agents/skills/run-review/SKILL.md`) before pushing.

| Rule | Read when | Enforced by |
|---|---|---|
| A function reads at one level, in paragraphs with a blank line between steps; every layer, type and file pays for itself ([readability](docs/standards/readability.md)) | writing or splitting a function, adding a type, file or target | review; cognitive complexity: clang-tidy |
| Names read right at the call site; one word per concept; SPEC.md's words ([naming](docs/standards/naming.md)) | naming anything | review; spelling: clang-tidy |
| No comments by default; headers give the contract; outside facts cite their source ([comments](docs/standards/comments.md)) | writing a comment or a public header | review |
| Tests: independent expectations, public surface, red once, never weakened ([testing](docs/standards/testing.md)) | writing or changing a test | review; `task verify` runs every tier that runs here; sleeps: clang-tidy |
| Failure in the result, `[[nodiscard]]`; no exception across an interface; reported once ([errors](docs/standards/errors.md)) | writing a fallible function, calling a throwing dependency, logging | warnings as errors; review |
| Threads owned and joined; consumer code never on a library thread; no call waits for the network ([threads](docs/standards/threads.md)) | starting a thread, adding shared state or a public call | review; banned functions: clang-tidy; the fake-server tests |
| Entries from a game, loader or mod are thin; nothing crosses; `DllMain` only starts a thread ([entry-points](docs/standards/entry-points.md)) | adding an export, detour, host function or thread entry | review; exception escape: clang-tidy; `reload-test.ps1` |
| **The hot-reload contract is an ABI**: an incompatible change to `mod.h` bumps `GML_MOD_ABI_VERSION`, marks new members `Since ABI <n>` and says so in the commit ([hot-reload/AGENTS.md](hot-reload/AGENTS.md)) | changing `mod.h` or `mod.hpp` | `GML_MOD` refuses another ABI; review |
| **Public headers are an API**: an incompatible change bumps `project(VERSION)` with a note in the commit; before pushing, code-vein-ap builds against the change (configured with `-DFETCHCONTENT_SOURCE_DIR_GAME-MOD-LIBS=<this checkout>`); consumers move their pins themselves | changing anything under `include/` or a target | review; building code-vein-ap |
| **archipelago/SPEC.md binds the client**; a behaviour change updates it in the same commit ([archipelago/AGENTS.md](archipelago/AGENTS.md)) | changing `archipelago/` | the unit, fake-server and smoke tests |
| **Windows builds are reproducible**: the same commit gives the same bytes in any build folder; the host's types stay out of anonymous namespaces ([ARCHITECTURE.md](docs/ARCHITECTURE.md#reproducible-builds)) | adding a type to the host, changing build flags | the host's post-build check; review |
| **Never ship the hot-reload host**; nothing may make a release need it | anything about installing or loading the host | review |
| Every download is pinned with a hash and listed with its license in its library's README. Self-hosted Renovate (`.renovaterc.json5`, `.renovate/`, the `Renovate` workflow) opens update pull requests for them, the actions and `flake.lock`, and nothing merges by itself. A download stays a GitHub `URL` with its version in it (a release, or a commit for a repository without one), plus `URL_HASH`, so Renovate finds it and `.renovate/refresh-url-hashes.sh` refreshes the hash. Not a git commit: some downloads are release assets that no commit holds (safetyhook's amalgamated zip, nlohmann/json's headers), a commit pin clones a history (nlohmann/json, Mbed TLS) on every clean configure where an archive is one file, and `URL_HASH` is SHA-256 of exactly the bytes built. A consumer pins game-mod-libs the same way (README, "Using it in a project") | adding or changing a dependency | `URL_HASH`; Renovate |
| Formatting | always | clang-format, gersemi, alejandra (`task fmt`, `task verify`) |
| No one developer's setup in the repository: no machine names or local paths | adding files, paths or tooling | review |
| Commit messages are in the past tense like the history ("Added …"), and say why | committing | review |
