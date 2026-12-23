---
rule: Names are judged at the call site; types are nouns, operations are verbs, conversions say their direction, and one concept has one word.
read-when: Naming a function, type, variable, target or file, or renaming one.
---

# Naming

A name is right when the line that uses it reads as a sentence:
`client.check(location_id)`, `if (auto contents = client.lookup(location)) ...`.

- **Types are nouns** (`SaveBinding`, `CheckLog`, `ItemBatch`). **Operations are verbs**
  (`connect`, `check`, `mark_applied`, `retry_held`). A function that only answers a question may
  be named for the answer (`server_rollback()`, `collected(location)`, `generation()`).
- **Conversions say their direction**: `encode` / `decode`, `narrow` (a path to UTF-8). Not
  `convert` or `string` alone.
- **One word per concept, everywhere.** A location the player reached is a *check*; what the
  server gives the slot is an *item*; a save's link to its slot is its *binding*. Don't mix
  *check*, *pickup* and *location* for the same thing (a *pickup* is an own-world item granted at
  a check: a different concept). SPEC.md's "Words" section is the vocabulary for the
  Archipelago client; new names use it.
- **Use Archipelago's and Windows' own names** for their things (`LocationChecks`, `RoomInfo`,
  `slot_data`, `HMODULE`), so a reader can search for them in the protocol documentation.
- **Public names are API.** Renaming a public type, function or target is an incompatible change
  (AGENTS.md, "Public headers are an API").
- **Spelling convention** (checked by clang-tidy's `readability-identifier-naming`; a macro's `GML_` prefix by review):

  | Kind | Style | Example |
  |---|---|---|
  | namespace | `lower_case`, under `gml` | `gml::archipelago`, `gml::mod` |
  | type, enum | `CamelCase` | `SaveBinding`, `CheckResult` |
  | enumerator | `CamelCase` | `CheckResult::SavedOffline` |
  | function, variable, parameter, public field | `lower_case` | `pending_items`, `applied_count` |
  | private and protected data member | `lower_case_` | `catch_up_end_` |
  | constant (`constexpr`, `const` at namespace scope) | `kCamelCase` | `kMagic`, `kVersion` |
  | macro | `GML_UPPER_CASE` | `GML_MOD`, `GML_MOD_ABI_VERSION` |
  | C ABI (`mod.h`) | `gml_mod_lower_case` | `gml_mod_host`, `gml_mod_init` |
  | CMake target | `gml_<library>_<part>`, exported as `gml::<name>` | `gml_archipelago_core`, `gml::archipelago-core` |
  | file | `lower_case.cpp` / `.hpp` | `item_list_cache.cpp` |

- **Abbreviations** only where the domain uses them (`ap`, `ws`, `ctx`); spell out the rest.

## Why

A wrong name is a bug that waits: `lookup()` that connects to the server, or `items()` that
returns only the held ones, misleads every caller. Mixed words for one concept make search fail:
a reader looking for every place the client sends checks misses the one called
`flush_locations`. In a library, a name also binds every consumer that already calls it.

## Boundary test

*Read the changed call sites aloud: does each one say what happens, without opening the
callee?*

- Passes: `auto batch = client.pending_items(64);`
- Fails: `auto b = client.get(64);` (get what? does it wait?)
- Fails: a new `find_location` beside the existing `lookup`, for the same cache.
