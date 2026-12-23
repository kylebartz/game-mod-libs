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
| [readability](readability.md) | a function reads like pseudo-code at one level; every layer, type and file pays for itself |
| [naming](naming.md) | judged at the call site; nouns for types, verbs for operations, one word per concept |
| [comments](comments.md) | none by default; headers give the contract; protocol and platform facts cite their source |
| [testing](testing.md) | independent expectations, public surface, red once, never weakened |
| [errors](errors.md) | failure in the result, never an exception across an interface, reported once |
| [threads](threads.md) | each thread owned and joined; consumer code never runs on the library's threads |
| [entry-points](entry-points.md) | where a game, a loader or a mod calls in: thin, no exception crosses, failure contained |

## Checks

| Check | Rule it holds | Where | Since |
|---|---|---|---|
| clang-format | formatting (Google style, 100 columns) | `.clang-format`, `task fmt` | now |
| Compiler warnings | `/W4` (MSVC), `-Wall -Wextra` (gcc, clang), on our targets only, as errors in the strict presets (`task verify`); dependencies' headers are SYSTEM | `cmake/options.cmake` (`gml_options`) | now |
| CMake warnings | developer warnings are errors in the strict presets; uninitialised variables are reported | `CMakePresets.json` (`strict`) | now |
| `task verify` | everything here, the same locally and in CI | `Taskfile.yaml`, CI runs it as is | now |
| Pinned downloads | every dependency fetched with a hash | `URL_HASH` in the `CMakeLists.txt`; Renovate refreshes it | now |
| clang-tidy | static analysis, naming ([naming](naming.md)), banned functions | `.clang-tidy` | #6 |
| gersemi | CMake formatting | `.gersemirc`, `task fmt` | now |

## Debt

A check that is right for the code but still has findings is **debt**: it is listed in the
check's configuration (`.clang-tidy`, once #6 lands) with its count and the change that will fix
the findings, and turned on in that change, never in bulk. That list is the one place debt is
recorded.

## Exceptions

A justified violation of a page carries a marker on the line or block:

```cpp
// std-exception: threads -- MinHook needs the old trampoline alive until calls in it leave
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
