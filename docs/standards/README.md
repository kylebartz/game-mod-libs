# Code standards

The rules for this repository's code: C and C++ in `hot-reload/` and `archipelago/`, and the
CMake files. The index of every rule, with where it is enforced, is in
[AGENTS.md](../../AGENTS.md#rules). A rule that only one library has lives with that library
(`hot-reload/AGENTS.md`, `archipelago/AGENTS.md`).

These pages started as a copy of code-vein-ap's standards and are owned here; nothing keeps the
two in step.

A rule lives in one of two places:

- **A check**, when a machine can hold it: a compiler warning, a clang-tidy check, a CMake target
  edge, a formatter, a script in `task verify`. A check is not argued in review.
- **A page** here, when applying it takes judgment. Each page has frontmatter with the `rule` (one
  line) and `read-when` (when a writer should open it), then **Why** (the failure it prevents) and
  a **Boundary test**: one question a reviewer can answer from the diff, with shapes that pass and
  shapes that fail.

| Page | Rule |
|---|---|
| [readability](readability.md) | a function reads like pseudo-code at one level, in paragraphs with a blank line between steps; every layer, type and file pays for itself |
| [naming](naming.md) | judged at the call site; nouns for types, verbs for operations, one word per concept |
| [comments](comments.md) | none by default; headers give the contract; protocol and platform facts cite their source |
| [testing](testing.md) | independent expectations, public surface, red once, never weakened |
| [errors](errors.md) | failure in the result, never an exception across an interface, reported once |
| [threads](threads.md) | each thread owned and joined; consumer code never runs on the library's threads |
| [entry-points](entry-points.md) | where a game, a loader or a mod calls in: thin, no exception crosses, failure contained |

## Checks

| Check | Rule it holds | Where | Since |
|---|---|---|---|
| clang-format | formatting (Google style: 2-space indents, 100 columns), includes sorted and grouped (`windows.h` first) | `.clang-format`, `task fmt` | now |
| Compiler warnings | MSVC `/W4 /permissive-` and its extra level-4 list; clang and gcc `-Wall -Wextra` with `-Wshadow`, `-Wconversion`, `-Wold-style-cast`, `-Wformat=2` and the rest; on our targets only, as errors in the strict presets (`task verify`); dependencies' headers are SYSTEM | `cmake/options.cmake` (`gml_options`) | now |
| CMake warnings | developer warnings are errors in the strict presets; uninitialised variables are reported | `CMakePresets.json` (`strict`) | now |
| `task verify` | everything here, the same locally and in CI | `Taskfile.yaml`, CI runs it as is | now |
| Pinned downloads | every dependency fetched with a hash | `URL_HASH` in the `CMakeLists.txt`; Renovate refreshes it | now |
| clang-tidy | static analysis, naming ([naming](naming.md)), cognitive complexity ([readability](readability.md)), exceptions escaping entry functions ([entry-points](entry-points.md)), banned functions (console output, sleeps, thread creation other than an owned `std::thread`, `detach`) | `.clang-tidy` (nested ones in `hot-reload/host`, `hot-reload/examples`, `archipelago/tests`), `task lint` | now |
| Reproducible host | the hot-reload host DLL holds no name from an anonymous namespace, so it is the same in any build folder ([ARCHITECTURE.md](../ARCHITECTURE.md#reproducible-builds)) | `cmake/check-reproducible.cmake`, after the host links (`hot-reload/CMakeLists.txt`) | now |
| Exception markers | every `NOLINT` and `std-exception` names its check or page and gives a reason (below) | `tools/check_markers.py` with `tools/markers.toml`, `task markers` | now |
| gersemi | CMake formatting (2-space indents, 100 columns, like the C++) | `.gersemirc`, `task fmt` | now |

## Debt

A check that is right for the code but still has findings is **debt**: it is listed in the
check's configuration (`.clang-tidy`, compiler warnings included) with its count and the change that will fix
the findings, and turned on in that change, never in bulk. That list is the one place debt is
recorded.

## Exceptions

A justified violation of a page carries a marker on the line or block:

```cpp
// std-exception: threads -- the old trampoline must live until calls in it leave
```

A `NOLINT` names its check and gives a reason the same way:

```cpp
// NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast) -- the C ABI passes the handler as void*
```

A marker without a page or check, or without a reason after `--`, is itself a violation.

## Adding a rule

- A correction seen twice in review (or in an agent's work) becomes a rule. Before it stays prose,
  try to make it a check. A page is for what a check can't hold.
- A new page follows the format above and gets a row here and in the AGENTS.md index.
- A rule that turns into a check moves: its row here goes to "Checks", and the page shrinks to
  what still needs judgment (or goes away).
