# Agent guide

Libraries for native (C++ DLL) game mods on Windows, consumed by game projects through CMake
FetchContent pinned to a commit (code-vein-ap is one). Read README.md first; it covers using and
building the repository.

## Layout

*   `hot-reload/` (`GML_HOT_RELOAD`): the host/mod contract (`include/gml/mod_abi.h`, plain C, and
    its C++ wrapper `mod.h`), the host DLL (`host/`, Windows only; its private headers in
    `internal/`), a fake game and sample mod
    (`examples/`), the end-to-end reload test (`tests/reload-test.ps1`), the hook test
    (`tests/hook_test.cc`, Windows) and the logging test (`tests/log_format_test.cc`, any platform).
    Its README is the user guide.
*   `archipelago/` (`GML_ARCHIPELAGO`): the Archipelago client core (`include/gml/archipelago/`,
    `src/`, and `internal/` for the headers only its own sources include), its unit, fake-server
    and real-server smoke tests (`tests/`). Portable C++20: it also builds and is tested natively
    on Linux.
*   Each library is optional; a consumer turns off what it doesn't use, and pays for no download
    it doesn't need.
*   `docs/`: the code standards (`standards/`) and the current structure (`ARCHITECTURE.md`). Each
    library also has an `AGENTS.md` with its own rules.
*   `cmake/clang-cl-cross.cmake`: the cross toolchain (clang-cl against `$WINSDK_DIR`).
*   `cmake/options.cmake`: `gml_options`, the warnings, standard and definitions of our own targets.
*   `CMakePresets.json`: `msvc` (Windows), `cross` (clang-cl from Linux/macOS), `native` (the
    portable parts and their tests; always strict, with ASan and UBSan); `msvc-strict` and
    `cross-strict` with the compiler's and CMake's warnings as errors; `native-tsan` and `msvc-asan`
    (the tests under ThreadSanitizer and MSVC's AddressSanitizer), `native-coverage`.
*   `flake.nix`: the dev shells (`default` with the cross toolchain and Windows SDK, which CI uses
    on Linux; `native` without them, for `task build` and `task test`) and the formatter (`nix fmt`,
    `nix fmt -- --check`).
*   `.clang-tidy` (and nested ones where a directory differs, each with its reason): the static
    analysis, with the disabled checks and the debt. `CPPLINT.cfg`, `.pylintrc`, `ruff.toml` and
    `.markdownlint-cli2.jsonc`: the other linters of each language's guide
    (`docs/standards/style.md`). `tools/check_markers.py`: the marker check,
    shared with code-vein-ap (this repository keeps the copy), with this repository's rules in
    `tools/markers.toml`.
*   `checks.yaml`: the inventory of the checks, each with its rule, its command and its
    configuration. `tools/structure.py` (shared like the marker check; `tools/structure.toml`)
    generates the rules table below and the standards' checks table from it and the pages, and
    checks the structure.

## Commands

`Taskfile.yaml`, in the Nix dev shell (`nix develop`) or a Visual Studio developer prompt on
Windows (README, "Building"):

*   `task verify`: the gate. Format check, the linters, the marker and structure checks (Linux
    and macOS, in the default dev shell), build with warnings as errors, every test that runs on
    this platform. CI runs exactly this, one part per job (`task verify-checks`, `verify-tests`,
    `verify-sanitizers`, `verify-smoke`); run it before pushing.
*   `task lint`: each language's linters (docs/standards/style.md): `task lint-cpp` (clang-tidy
    on the cross build's compile database, and cpplint), `task lint-python` (pylint),
    `task lint-shell` (shellcheck), `task lint-markdown` (markdownlint). `task markers`,
    `task structure`.
*   `task generate`: rewrite the rules tables after changing a page's frontmatter or
    `checks.yaml`.
*   `task build` / `task test` (`PRESET=msvc|cross|native`; the default is `msvc` on Windows,
    `native` elsewhere; `test` then runs the sanitizer build that goes with it), `task smoke` (real
    Archipelago server, x86_64 Linux), `task coverage`.
*   `task fmt`: format C/C++, CMake, Nix and Python (Markdown is only checked). Run it before
    committing.

A check belongs in a task that `verify` runs, never only in the CI workflow, and has an entry in
`checks.yaml` changed in the same commit as its configuration.

## Rules

Code standards: [docs/standards/](docs/standards/README.md), each page with its reason and a
boundary test; the current structure: [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md). Each library
has its own rules in its `AGENTS.md` ([hot-reload](hot-reload/AGENTS.md),
[archipelago](archipelago/AGENTS.md)); read them before changing it. Open a page when its "read
when" applies. A justified exception is marked `// std-exception: <page> -- <reason>`; a `NOLINT`
names its check and a reason (`task markers` checks both). An exception that ends with an issue
says `until #N` (`// std-exception: <page> until #N -- <reason>`), and `task structure` fails
once issue N is closed; so does a debt entry in `.clang-tidy` that names a closed issue.

Review of a change against the standards: [docs/REVIEW.md](docs/REVIEW.md); run it with the
`run-review` skill (`.agents/skills/run-review/SKILL.md`) before pushing.

The table is generated (`task generate`): a row for each page, from its frontmatter, and one for
each `checks.yaml` entry with a `read-when`.

<!-- begin rules table: task generate writes it -->
| Rule | Read when | Enforced by |
|---|---|---|
| A change says why in a past-tense commit message, holds no one's own setup, pins each download by URL and hash with its license listed, bumps project(VERSION) for an incompatible public header after building code-vein-ap against it, and never makes a release need the hot-reload host ([changes](docs/standards/changes.md)) | Committing, adding a file, path, tool or dependency, changing anything under include/ or a target, or anything about installing or loading the host. | review; pinned downloads (`task build`) |
| Comments follow Google's Comments rules; every fact forced by a protocol, a platform or a dependency keeps a comment with its source ([comments](docs/standards/comments.md)) | Writing a comment, a public header, or code shaped by Archipelago, Windows or a dependency's behaviour. | review; cpplint (`task lint-cpp`) |
| Where a game, a loader or a mod calls in (DLL exports, DllMain, hook detours, the host's callbacks, thread entries), the entry is thin, lets no exception or crash cross, and contains a failure in one place ([entry-points](docs/standards/entry-points.md)) | Adding or changing an export, DllMain, a detour, a function in gml_mod_host, a call from the host into the mod, or a thread entry. | review; clang-tidy's exception escape (`task lint-cpp`); the reload test (`task test`) |
| A function that can fail says so in its result, marked [[nodiscard]]; no exception crosses a public interface or the C ABI; a failure is reported once, where it is handled ([errors](docs/standards/errors.md)) | Writing a function that can fail, calling a library that throws, or reporting an error. | review; compiler warnings (`task verify`); clang-tidy's banned functions (`task lint-cpp`) |
| Names follow Google's Naming rules (C's for the C ABI); a name is judged at the call site, Archipelago's and Windows' things keep their own names, and one concept has one word ([naming](docs/standards/naming.md)) | Naming a function, type, variable, target or file, or renaming one. | review; clang-tidy's naming (`task lint-cpp`) |
| Functions are short and focused as Google asks, read at one level of detail, in paragraphs with one blank line between steps, and every layer, type and file pays for itself ([readability](docs/standards/readability.md)) | Writing or splitting a function, or adding a type, file, target or layer. | review; clang-tidy's cognitive complexity (`task lint-cpp`) |
| Every language follows one published style guide in full (Google's for C++, Python, shell and Markdown; alejandra for Nix; gersemi for CMake); the only departures are the ones listed here, each with its reason ([style](docs/standards/style.md)) | Always; a style question is answered from the language's guide, and a new departure is added here first. | review; formatting (`task fmt-check`); clang-tidy (`task lint-cpp`); cpplint (`task lint-cpp`); pylint (`task lint-python`); shellcheck (`task lint-shell`); markdownlint (`task lint-markdown`) |
| A test takes its expectations from an independent source, drives the public surface, is proven red once, and is never weakened to get green ([testing](docs/standards/testing.md)) | Writing or changing a test, or changing code a test covers. | review; clang-tidy's banned functions (`task lint-cpp`); the tests (`task verify`); sanitizers (`task test`) |
| Every thread a library starts is owned, stopped and joined by what started it; shared state is guarded and says by what; consumer code never runs on a library's thread, and no call waits for the network or for a game thread that may be waiting for it ([threads](docs/standards/threads.md)) | Starting a thread, adding shared state or a lock, waiting on another thread, or adding a call a consumer makes from its game thread. | review; clang-tidy's banned functions (`task lint-cpp`); sanitizers (`task test`); the fake-server tests (`task test`) |
| each language formatted as its guide has it, at 100 columns (C and C++ clang-format's Google style, includes grouped as Google orders them with windows.h first; Python ruff, its imports grouped as Google's; CMake gersemi; Nix alejandra) | Always; run `task fmt` before committing. | formatting (`task fmt-check`) |
| The hot-reload contract is an ABI; an incompatible change to mod_abi.h bumps GML_MOD_ABI_VERSION, marks new members `Since ABI <n>` and says so in the commit; GML_MOD refuses a host of another ABI | Changing mod_abi.h or mod.h. | the mod's ABI check (`task test`); review ([hot-reload/AGENTS.md](hot-reload/AGENTS.md)) |
| archipelago/SPEC.md binds the client; a behaviour change updates it in the same commit, with the unit, fake-server or smoke test that shows it | Changing archipelago/. | the client's tests (`task test`); review ([archipelago/AGENTS.md](archipelago/AGENTS.md)) |
| Windows builds are reproducible; the hot-reload host DLL holds no name from an anonymous namespace, so it is the same in any build folder | Adding a type to the host, or changing build flags. | reproducible host (`task build`); review ([docs/ARCHITECTURE.md#reproducible-builds](docs/ARCHITECTURE.md#reproducible-builds)) |
<!-- end rules table -->
