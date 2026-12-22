# game-mod-libs

Libraries for native (C++ DLL) game mods on Windows. Each one is a folder with its own README:

| Library | What it does |
|---|---|
| [`hot-reload`](hot-reload/README.md) | Reloads a mod DLL inside a running game when it is rebuilt. For development. |
| [`archipelago`](archipelago/README.md) | The client core of an [Archipelago](https://archipelago.gg) multiworld mod. |

## Using it in a project

Pull the repository once, pinned to a commit, and turn off the libraries you don't use:

```cmake
include(FetchContent)
FetchContent_Declare(game-mod-libs
  GIT_REPOSITORY https://github.com/kylebartz/game-mod-libs.git
  GIT_TAG <commit>)
set(GML_HOT_RELOAD ON)
FetchContent_MakeAvailable(game-mod-libs)
```

Each library's README lists the targets it provides.

## Building

Same as any CMake project, with presets for MSVC on Windows (`cmake --workflow --preset msvc`)
and for cross-compiling from Linux or macOS with clang-cl (`cmake --workflow --preset cross`, in
the Nix dev shell, which needs the Microsoft Visual Studio license accepted: see `flake.nix`).
The parts that aren't Windows-specific also build natively, where their tests run
(`cmake --workflow --preset native`, in the dev shell; `nix develop .#native` is a smaller shell
for just that). Built from this repository, the examples and test programs are installed to
`build/<preset>/stage/bin`.

CI (`.github/workflows/ci.yml`) builds with warnings as errors and runs the tests: on Windows with
the `msvc` preset (the Archipelago unit and fake-server tests, and hot-reload's
`reload-test.ps1`), and on Linux with the `native` preset in `nix develop .#native` (the same
tests, and the smoke test against a real Archipelago server).

Format with `nix fmt` (clang-format for C/C++, alejandra for Nix; `.clang-format` holds the style).
`.clangd` points clangd at the cross build's `compile_commands.json`.

## License

MIT: see [LICENSE](LICENSE).
