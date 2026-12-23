---
rule: Names follow Google's Naming rules (C's for the C ABI); a name is judged at the call site, Archipelago's and Windows' things keep their own names, and one concept has one word.
read-when: Naming a function, type, variable, target or file, or renaming one.
---

# Naming

Spelling is [Google's](https://google.github.io/styleguide/cppguide.html#Naming), checked by
clang-tidy's `readability-identifier-naming` and cpplint:

| Kind | Google's spelling | Here |
|---|---|---|
| type, enum, concept, type alias | `CamelCase` | `SaveBinding`, `CheckResult` |
| function, method | `CamelCase`; an accessor may be named like what it returns | `PendingItems`, `Host::OnCommand`, `gml::mod::CurrentHost()` |
| variable, parameter, struct member | `snake_case` | `applied_count`, `check_log_dir` |
| class data member | `snake_case_` | `catch_up_end_` |
| constant, enumerator | `kCamelCase` | `kLineSize`, `CheckResult::kSavedOffline` |
| namespace | `snake_case`, under `gml` | `gml::archipelago`, `gml::mod` |
| macro | `GML_UPPER_CASE` | `GML_MOD`, `GML_MOD_ABI_VERSION` |
| file | `snake_case.cc` / `.h` | `item_list_cache.cc`, `gml/mod_abi.h` |
| include guard | `<PATH>_<FILE>_H_` (cpplint) | `ARCHIPELAGO_INCLUDE_GML_ARCHIPELAGO_ITEMS_H_` |

The C ABI (`gml/mod_abi.h`) is C, named in C's convention with the library's prefix:
`gml_mod_host`, `gml_mod_init`, `GML_MOD_LOG_INFO` ([style](style.md), what the guide allows).
clang-tidy's naming check exempts `gml_mod_*`; `wswrap.hpp` keeps the names apclientpp calls,
each marked.

clang-tidy doesn't report a name used inside a macro's body (it can't rename it there): review
checks those, such as `GML_MOD`'s.

Google's guide doesn't name CMake targets: a library's targets are `gml_<library>_<part>`,
exported as `gml::<name>` (`gml_archipelago_core`, `gml::archipelago-core`).

Google asks for names a reader understands without context. This repository adds three rules for
what Google leaves open:

*   **The call site reads as a sentence**: `client.Check(location_id)`,
    `if (auto contents = client.Lookup(location)) ...`. Types are nouns (`CheckLog`, `ItemBatch`),
    operations verbs (`Connect`, `MarkApplied`, `RetryHeld`); a function that answers a question
    may be named for the answer (`InServerRollback()`, `Collected(location)`), and a conversion
    says its direction (`Encode` / `Decode`, `Narrow` for a path to UTF-8).
*   **One word per concept, everywhere.** A location the player reached is a *check*; what the
    server gives the slot is an *item*; a save's link to its slot is its *binding*. Don't mix
    *check*, *pickup* and *location* for the same thing (a *pickup* is an own-world item granted
    at a check: a different concept). SPEC.md's "Words" section is the vocabulary for the
    Archipelago client; new names use it.
*   **Archipelago's and Windows' own names** for their things (`LocationChecks`, `RoomInfo`,
    `slot_data`, `HMODULE`), so a reader can search for them in the protocol's documentation.
    Abbreviations only where the domain uses them (`ap`, `ws`, `ctx`); Google's rule spells out
    the rest.

## Why

A wrong name is a bug that waits: `Lookup()` that connects to the server, or `Items()` that
returns only the held ones, misleads every caller. Mixed words for one concept make search fail:
a reader looking for every place the client sends checks misses the one called
`FlushLocations`. In a library, a name also binds every consumer that calls it.

## Boundary test

*Read the changed call sites aloud: does each one say what happens, without opening the
callee, in Google's spelling?*

*   Passes: `auto batch = client.PendingItems(64);`
*   Fails: `auto b = client.Get(64);` (get what? does it wait?)
*   Fails: a new `FindLocation` beside the existing `Lookup`, for the same cache, or a
    `pending_items`.
