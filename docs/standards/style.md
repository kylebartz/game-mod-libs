---
rule: Every language follows one published style guide in full (Google's for C++, Python, shell and Markdown; alejandra for Nix; gersemi for CMake); the only departures are the ones listed here, each with its reason.
read-when: Always; a style question is answered from the language's guide, and a new departure is added here first.
---

# Style guides

Each language follows a published guide, not rules of our own. Where a page in this folder says
more, it adds a rule the guide doesn't cover (threads, entry points, errors, the hot-reload
contract); it never restates or overrides the guide.

| Language | Guide | Checked by |
|---|---|---|
| C++ | [Google C++ Style Guide](https://google.github.io/styleguide/cppguide.html); the [C++ Core Guidelines](https://isocpp.github.io/CppCoreGuidelines/CppCoreGuidelines) where Google says nothing | clang-format (`BasedOnStyle: Google`), clang-tidy (`google-*`, `cppcoreguidelines-*`, naming), cpplint |
| C (`gml/mod_abi.h`) | the same guide, with C's naming (below) | the same |
| Python (`tools/`) | [Google Python Style Guide](https://google.github.io/styleguide/pyguide.html) | ruff (format, imports in Google's grouping, docstrings in Google's layout), pylint (Google's pylintrc) |
| Shell | [Google Shell Style Guide](https://google.github.io/styleguide/shellguide.html) | shellcheck |
| Markdown | [Google Markdown style guide](https://google.github.io/styleguide/docguide/style.html) | markdownlint |
| Nix | alejandra's style | alejandra |
| CMake | gersemi's style (CMake has no published guide), 2-space indents | gersemi |

`task fmt` formats every language that has a formatter; `task fmt-check` and `task lint` check
them, in `task verify`.

## Departures

The maintainer's decisions, and nothing else:

*   **100 columns, not 80**, in every language that has a limit: a declaration with a
    `std::expected` or a `std::optional<std::vector<Item>>` and a parameter or two fits on one
    line.
*   **C++23 for the hot-reload host, not C++20** (Google: "code should target C++20"): its errors
    are `std::expected` (`gml/host/hooks.h`), and the hook test prints with `std::println`. The
    Archipelago client and `gml/mod.h` need only C++20, so a consumer can build them with less.
*   **Exceptions are caught where the standard library or a dependency throws**
    ([errors](errors.md), [entry-points](entry-points.md)). Google's "Windows Code" turns
    exceptions on only so the STL compiles, and says to write no exception handling of our own;
    we catch them because apclientpp's sends throw by design, the standard library throws on
    allocation and on bad input, and the client is the same code on Linux. No exception of ours is
    thrown on purpose, and none crosses a public interface.
*   **`<filesystem>` in the Archipelago client and the host** (Google bans the header): the
    client's caches and check log are files on Windows and Linux, and `std::filesystem` is the one
    portable layer with Unicode paths on Windows. Its paths are in the public API
    (`Config::check_log_dir`, `CheckLog::Open`). cpplint's `build/c++17`, whose one header it is,
    is filtered in `CPPLINT.cfg`.

What Google's guide allows and the code uses, so not a departure:

*   **The C ABI follows C's convention**: lowercase with the library's prefix (`gml_mod_host`,
    `gml_mod_init`, `GML_MOD_LOG_INFO`). `gml/mod_abi.h` is plain C, and Google's "Exceptions to
    Naming Rules" lets a name analogous to a C entity follow C's scheme. The C++ wrapper over it
    (`gml/mod.h`: `Host::Info`, `Host::OnCommand`) is Google's.
*   **wswrap's names in `archipelago/src/wswrap/wswrap.hpp`**: the file stands in for
    black-sliver/wswrap, which apclientpp (a dependency we don't change) includes as
    `<wswrap.hpp>`, tests for by its guard `_WSWRAP_HPP`, and calls as `send`, `poll` and
    `get_ok_connect_interval`. Those keep wswrap's spelling, each marked; what apclientpp doesn't
    call is Google's. `load` and `save` in `session.cc` override apclientpp's
    `APDataPackageStore`, and keep its names the same way.
*   **Windows' and Archipelago's own names** in calls to them (`HMODULE`, `DWORD`, `LocationChecks`,
    `slot_data`), since Google keeps a name that follows an existing convention.

Where a tool reads the guide differently from the guide, the tool's configuration says why:
`CPPLINT.cfg` (clang-format's layout), `.clang-tidy` and `ruff.toml`.

## Why

A published guide answers style questions before they are asked, the same way in every file and
in both repositories, and a reader or agent who knows the guide already knows the code. Rules of
our own had to be argued, learned and kept consistent by hand: the naming table spelled
functions as the standard library does, which no written guide defines, while the types and
constants were Google's.

## Boundary test

*Does the change follow its language's guide, and is every place it doesn't listed under
Departures or under what the guide allows?*

*   Passes: a new `Client::PendingCheckCount()`, declared with a comment saying what it counts.
*   Passes: a new member of `gml_mod_host` named `set_command_handler`, in C's convention.
*   Fails: `pending_check_count()` (the guide's functions are `CamelCase`), or a new house rule
    on this page that restates the guide.
*   Fails: a script with 120-column lines, or a new `<ratio>` include, with no entry under
    Departures.
