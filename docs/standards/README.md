# Code standards

The rules for this repository's code: C and C++ in `hot-reload/` and `archipelago/`, and the
CMake files. The index of every rule, with where it is enforced, is in
[AGENTS.md](../../AGENTS.md#rules). A rule that only one library has lives with that library
(`hot-reload/AGENTS.md`, `archipelago/AGENTS.md`).

These pages started as a copy of code-vein-ap's standards and are owned here; nothing keeps the
two in step.

A rule lives in one of two places:

*   **A check**, when a machine can hold it: a compiler warning, a clang-tidy check, a CMake target
    edge, a formatter, a script in `task verify`. A check is not argued in review.
*   **A page** here, when applying it takes judgment. Each page has frontmatter with the `rule` (one
    line) and `read-when` (when a writer should open it), then **Why** (the failure it prevents) and
    a **Boundary test**: one question a reviewer can answer from the diff, with shapes that pass and
    shapes that fail.

## Checks

Every check has an entry in [checks.yaml](../../checks.yaml), changed in the same commit as its
configuration; this table is generated from it (`task generate`).

<!-- begin checks table: task generate writes it -->
| Check | Rule it holds | Where | Run by |
|---|---|---|---|
| Formatting | each language formatted as its guide has it, at 100 columns (C and C++ clang-format's Google style, includes grouped as Google orders them with windows.h first; Python ruff, its imports grouped as Google's; CMake gersemi; Nix alejandra) ([style](style.md)) | `.clang-format`, `.gersemirc`, `ruff.toml`, `flake.nix` | `task fmt-check` |
| Compiler warnings | MSVC /W4 /permissive- and its extra level-4 list; clang and gcc -Wall -Wextra with -Wshadow, -Wconversion, -Wold-style-cast, -Wformat=2 and the rest, and clang's -Wexit-time-destructors and -Wglobal-constructors on the libraries and examples (not the tests, as doctest registers each case through a global); on our targets only, as errors in the strict presets; dependencies' headers are SYSTEM ([errors](errors.md)) | `cmake/options.cmake` | `task verify` |
| CMake warnings | CMake's developer warnings are errors in the strict presets, and uninitialised variables are reported | `CMakePresets.json` | `task verify` |
| clang-tidy | static analysis (bugprone, clang-analyzer, concurrency, cppcoreguidelines, google, misc, modernize, performance, portability, readability), with every disabled check's reason and the debt counted ([style](style.md)) | `.clang-tidy`, `archipelago/tests/.clang-tidy`, `hot-reload/tests/.clang-tidy`, `hot-reload/examples/.clang-tidy` | `task lint-cpp` |
| cpplint | Google's linter for its C++ guide (license lines, include guards and order, banned headers and constructs), with the categories it misreads filtered and why ([style](style.md), [comments](comments.md)) | `CPPLINT.cfg`, `archipelago/src/wswrap/CPPLINT.cfg` | `task lint-cpp` |
| pylint | the Google Python Style Guide, as Google's pylintrc checks it, at 100 columns ([style](style.md)) | `.pylintrc` | `task lint-python` |
| shellcheck | the shell scripts, as the Google Shell Style Guide asks ([style](style.md)) | `Taskfile.yaml` | `task lint-shell` |
| markdownlint | the Google Markdown style guide (ATX headings, `*` lists indented 4, fenced code with its language), at 100 columns ([style](style.md)) | `.markdownlint-cli2.jsonc` | `task lint-markdown` |
| clang-tidy's naming | identifiers' case, by kind (readability-identifier-naming); it doesn't report a name used inside a macro's body (it can't rename it there), so review checks those ([naming](naming.md)) | `.clang-tidy` | `task lint-cpp` |
| clang-tidy's cognitive complexity | no function more complex than today's worst; the limit is lowered, never raised ([readability](readability.md)) | `.clang-tidy` | `task lint-cpp` |
| clang-tidy's banned functions | no console output, sleeps, thread creation other than an owned std::thread, or detach, each with its replacement in the message (bugprone-unsafe-functions) ([threads](threads.md), [testing](testing.md), [errors](errors.md)) | `.clang-tidy`, `archipelago/tests/.clang-tidy`, `hot-reload/tests/.clang-tidy`, `hot-reload/examples/.clang-tidy` | `task lint-cpp` |
| clang-tidy's exception escape | nothing escapes an entry function (bugprone-exception-escape) ([entry-points](entry-points.md)) | `.clang-tidy` | `task lint-cpp` |
| Exception markers | every NOLINT and std-exception names its check or page and gives a reason; address casts only in hot-reload/ | `tools/check_markers.py`, `tools/markers.toml` | `task markers` |
| Structure | the generated tables are current, every CLAUDE.md is the shim, every page has its frontmatter, every entry here and every citation in .agents resolves, the review prompt names no agent tool or CI service, and no exception or debt waits on a closed issue | `tools/structure.py`, `tools/structure.toml`, `checks.yaml` | `task structure` |
| The tests | every test tier that runs on this platform, built strict ([testing](testing.md)) | `archipelago/tests`, `hot-reload/tests` | `task verify` |
| Sanitizers | the tests again under AddressSanitizer and UndefinedBehaviorSanitizer (native), ThreadSanitizer (native-tsan) and MSVC's AddressSanitizer (msvc-asan) ([testing](testing.md), [threads](threads.md)) | `CMakePresets.json`, `cmake/options.cmake` | `task test` |
| The fake-server tests | the session against a scripted server, including its threads and reconnects ([threads](threads.md)) | `archipelago/tests/fake_server.cc`, `archipelago/tests/fake_server_test.cc` | `task test` |
| The reload test | the fake game and sample mod, reloaded end to end through the host ([entry-points](entry-points.md)) | `hot-reload/tests/reload-test.ps1` | `task test` |
| The mod's ABI check | The hot-reload contract is an ABI; an incompatible change to mod_abi.h bumps GML_MOD_ABI_VERSION, marks new members `Since ABI <n>` and says so in the commit; GML_MOD refuses a host of another ABI | `hot-reload/include/gml/mod_abi.h`, `hot-reload/tests/reload-test.ps1` | `task test` |
| The client's tests | archipelago/SPEC.md binds the client; a behaviour change updates it in the same commit, with the unit, fake-server or smoke test that shows it | `archipelago/SPEC.md`, `archipelago/tests` | `task test` |
| The smoke test | the client against a real Archipelago server (x86_64 Linux) | `archipelago/tests/smoke.cc`, `archipelago/tests/smoke-test.sh` | `task smoke` |
| Reproducible host | Windows builds are reproducible; the hot-reload host DLL holds no name from an anonymous namespace, so it is the same in any build folder | `cmake/check-reproducible.cmake`, `hot-reload/CMakeLists.txt` | `task build` |
| Pinned downloads | every dependency is fetched with its SHA-256, and Renovate opens its updates ([changes](changes.md)) | `archipelago/CMakeLists.txt`, `hot-reload/CMakeLists.txt`, `.renovaterc.json5`, `.renovate/refresh-url-hashes.sh` | `task build` |
| task verify | everything here, the same locally and in CI | `Taskfile.yaml`, `.github/workflows/ci.yml` | `task verify` |
<!-- end checks table -->

## Debt

A check that is right for the code but still has findings is **debt**: it is listed in the check's
configuration (`.clang-tidy`, compiler warnings included) with its count and the change that will
fix the findings, and turned on in that change, never in bulk. That list is the one place debt is
recorded.

## Exceptions

A justified violation of a page carries a marker on the line or block:

```cpp
// std-exception: readability -- one case per Archipelago command, read as the protocol's table
```

A `NOLINT` names its check and gives a reason the same way:

```cpp
// NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast) -- the C ABI passes the handler as void*
```

An exception that should end when an issue is fixed names the issue:

```cpp
// std-exception: threads until #N -- the old reader stays until the session owns the socket
```

`task structure` fails once issue N is closed, and so it does for a debt entry (above) that names
an issue as `(#N)`: the exception or the debt ends, or names the issue that holds it now. Without
network access that part is skipped with a notice.

A marker without a page or check, or without a reason after `--`, is itself a violation.

## Adding a rule

*   A correction seen twice in review (or in an agent's work) becomes a rule. Before it stays prose,
    try to make it a check. A page is for what a check can't hold.
*   A new page follows the format above; its row in the AGENTS.md index comes from its frontmatter
    (`task generate`).
*   A rule that turns into a check moves: it gets an entry in `checks.yaml`, and the page shrinks
    to what still needs judgment (or goes away).
