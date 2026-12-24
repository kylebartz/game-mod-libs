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
  URL https://github.com/kylebartz/game-mod-libs/archive/<commit>.tar.gz
  URL_HASH SHA256=<the archive's SHA-256>)
set(GML_HOT_RELOAD ON)
FetchContent_MakeAvailable(game-mod-libs)
```

That is how this repository pins its own downloads (AGENTS.md says why): the archive of a commit
and its hash (`curl -fsSL <url> | sha256sum`). Renovate can move the commit (the `git-refs`
datasource), and `.renovate/refresh-url-hashes.sh`, which works for any changed `URL`, the hash.

Each library's README lists the targets it provides.

## Building

Same as any CMake project, with presets for MSVC on Windows (`cmake --workflow --preset msvc`)
and for cross-compiling from Linux or macOS with clang-cl (`cmake --workflow --preset cross`, in
the Nix dev shell, which needs the Microsoft Visual Studio license accepted: see `flake.nix`).
The parts that aren't Windows-specific also build natively, where their tests run
(`cmake --workflow --preset native`, in the dev shell; `nix develop .#native` is a smaller shell
for just that, without `task lint`). `msvc-strict` and `cross-strict` are the same builds with
the compiler's and CMake's warnings as errors; `native` is always strict. Built from this
repository, the examples and test programs are installed to `build/<preset>/stage/bin`.

The tests also run under sanitizers: `native` has AddressSanitizer and
UndefinedBehaviorSanitizer, `native-tsan` ThreadSanitizer, and `msvc-asan` MSVC's
AddressSanitizer. `native-coverage` builds with gcc's coverage for `task coverage`. These are for
this repository's own builds (`GML_SANITIZE`, `GML_COVERAGE`); a consumer's build has none of it.

Warnings, the C++ standard and common definitions for this repository's own targets are on one
target, `gml_options` (`cmake/options.cmake`); dependencies' headers are system headers, so those
warnings never fire on them.

[Task](https://taskfile.dev) wraps the common commands (`task` lists them; the dev shell has it):

| Task | What |
|---|---|
| `task build` | configure and build a preset: `msvc` on Windows, `native` elsewhere, or `PRESET=<name>` |
| `task test` | build and run the tests: the Archipelago unit and fake-server tests (CTest), and on Windows hot-reload's `reload-test.ps1`; then CTest under the sanitizer build that goes with the preset (`native-tsan` after `native`, `msvc-asan` after `msvc`) |
| `task coverage` | the native tests' line coverage of the libraries (`native-coverage`, gcovr), with no floor (Linux and macOS) |
| `task smoke` | the Archipelago client against a real server (x86_64 Linux dev shell) |
| `task fmt` | format: clang-format for C/C++ (`.clang-format`), gersemi for CMake (`.gersemirc`), alejandra for Nix, ruff for Python and its imports (`ruff.toml`); `task fmt-check` checks it, changing nothing |
| `task lint` | every language's linters, each guide's (`docs/standards/style.md`), in the default dev shell: `lint-cpp` (clang-tidy, `.clang-tidy`, on the cross-strict build's compile database, and cpplint, `CPPLINT.cfg`), `lint-python` (pylint with Google's `.pylintrc`), `lint-shell` (shellcheck), `lint-markdown` (markdownlint, `.markdownlint-cli2.jsonc`) |
| `task markers` | every `NOLINT` and `std-exception` marker names its check or page and gives a reason, and a NOLINT for a check confined to some folders is in one of them (`tools/check_markers.py`, configured by `tools/markers.toml`); then the check's own tests |
| `task generate` | write the rules table in `AGENTS.md` and the checks table in `docs/standards/README.md` from the pages' frontmatter and `checks.yaml` (`tools/structure.py`) |
| `task structure` | the generated tables are current, every `CLAUDE.md` is the shim, every page has its frontmatter, every `checks.yaml` entry and every citation in `.agents` resolves, the review prompt names no agent tool or CI service, and no `until #N` exception or debt entry waits on a closed issue (skipped with a notice offline; `tools/structure.toml`); then the check's own tests |
| `task verify` | everything that runs on this platform: the format check, `lint`, `markers` and `structure` (not on Windows), `test` with the strict preset (`msvc-strict` then `msvc-asan`, `native` then `native-tsan`), and `smoke` (x86_64 Linux) |

CI (`.github/workflows/ci.yml`) runs `task verify`, one part per job so they run at once
(`verify-checks`, `verify-tests`, `verify-sanitizers`, `verify-smoke`): on Windows with MSVC, and
on Linux in `nix develop`, its builds through ccache. Run it before pushing.

`.clangd` points clangd at the cross build's `compile_commands.json`.

## License

MIT: see [LICENSE](LICENSE).
